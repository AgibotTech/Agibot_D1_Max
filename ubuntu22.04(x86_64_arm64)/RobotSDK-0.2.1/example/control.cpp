/**
 * @file control.cpp
 * @brief Robot SDK Interactive Control Example
 *
 * This example demonstrates complete interactive robot control functionality:
 * - Real-time robot motion control via keyboard input
 *   · 长按 W/A/S/D -> 对应方向持续移动，松开立即停止
 *   · 点按 W/A/S/D -> 对应方向点动一步（固定时长的短距离移动）
 * - 运行中可实时增加/减小移动速度（↑/↓ 或 < >）
 * - Mode switching, speed adjustment, posture control, light control commands,
 * etc.
 * - Asynchronous connection management
 *
 * Applicable scenarios:
 * - Remote robot teleoperation
 * - Feature testing and debugging
 * - SDK API feature demonstration
 *
 * 关键机制说明：
 *   SDK 文档中说明「最新的 Move 指令会维持 1s」，即 Move 是一条带 1s 超时的
 *   速度指令。因此：
 *     · 持续移动 = 在按键保持期间以 10Hz 周期重发同一条 Move 指令（看门狗式保活）
 *     · 松开停止 = 立即下发 Move(0,0,0)
 *   终端默认是行缓冲 + 回显模式（必须回车才收到字符），无法区分按下/松开，
 *   所以这里把 stdin 切换到 raw 模式（无回显、非规范模式），并用 poll 非阻塞读取。
 *   普通终端不上报「按键松开」事件，故采用时间判定：
 *     · 相邻两次按键事件间隔 <= kRepeatDetectMs -> 判定为长按（系统自动重复）
 *     · 长按后超过 kRepeatReleaseMs 没有新事件 -> 判定为松开
 *     · 只按下一次、超过 kTapReleaseMs 没有新事件 -> 判定为点动
 */

#include <poll.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "robot_sdk/sdk_client.hpp"

using namespace robot_sdk;

// Global control flags
static std::atomic<bool> g_running{true};
static std::atomic<bool> g_front_light_on{false};
static std::atomic<bool> g_back_light_on{false};
static std::atomic<bool> g_auto_mode_light_on{false};
static std::atomic<bool> g_led_auto_mode_on{true};
static std::atomic<bool> g_obstacle_avoidance_on{false};
static std::atomic<bool> g_estop_on{false};
static std::atomic<uint32_t> g_photo_task_id{1};

// Synchronization primitives
static std::mutex g_connect_mtx;
static std::condition_variable g_connect_cv;

// Robot state cache
static std::mutex g_state_mtx;
static RobotState g_robot_state;
static std::atomic<bool> g_robot_m1_12v{true};

// State string mappings

const std::unordered_map<SpeedLevel, const char*> g_speed_level_map = {
    {SpeedLevel::SPEED_LEVEL_SLOW, "Slow"},
    {SpeedLevel::SPEED_LEVEL_MEDIUM, "Medium"},
    {SpeedLevel::SPEED_LEVEL_HIGH, "High"},
    {SpeedLevel::SPEED_LEVEL_UNKNOWN, "Unknown"}};

const std::unordered_map<MotionStatus, const char*> g_motion_status_map = {
    {MotionStatus::MOTION_STATUS_STAND_UP, "StandUp"},
    {MotionStatus::MOTION_STATUS_WALK, "Walk"},
    {MotionStatus::MOTION_STATUS_BALANCE_STAND, "BalanceStand"},
    {MotionStatus::MOTION_STATUS_LIE_DOWN, "LieDown"},
    {MotionStatus::MOTION_STATUS_CRAWL, "Crawl"},
    {MotionStatus::MOTION_STATUS_CRAWL_WALK, "CrawlWalk"},
    {MotionStatus::MOTION_STATUS_LOCKED, "Locked"},
    {MotionStatus::MOTION_STATUS_CLIMB, "Climb"},
    {MotionStatus::MOTION_STATUS_STAIR, "Stair"},
    {MotionStatus::MOTION_STATUS_SLIM, "Slim"},
    {MotionStatus::MOTION_STATUS_GAIT, "Gait"},
    {MotionStatus::MOTION_STATUS_DSB, "DSB"},
    {MotionStatus::MOTION_STATUS_POS_CONTROL, "PosControl"},
    {MotionStatus::MOTION_STATUS_SK_WALK, "SkWalk"},
    {MotionStatus::MOTION_STATUS_SAND, "Sand"},
    {MotionStatus::MOTION_STATUS_UNKNOWN, "Unknown"}};

const std::unordered_map<MachineStatus, const char*> g_machine_status_map = {
    {MachineStatus::IDLE, "Idle"},
    {MachineStatus::REMOTE, "Remote"},
    {MachineStatus::OTA, "OTA"},
    {MachineStatus::RECHARGE, "Recharge"},
    {MachineStatus::MAPPING, "Mapping"},
    {MachineStatus::NAVIGATION, "Navigation"},
    {MachineStatus::SAFETY, "Safety"},
    {MachineStatus::SELFTEST, "SelfTest"},
    {MachineStatus::SOFT_SHUTDOWN, "SoftShutdown"},
    {MachineStatus::SILENCE, "Silence"},
    {MachineStatus::FOLLOW, "Follow"},
    {MachineStatus::TRACK, "Track"},
    {MachineStatus::UNDOCK, "Undock"},
    {MachineStatus::UNKNOWN, "Unknown"}};

// Signal handler function
void SignalHandler(int signal) {
  std::cout << "\n[INFO] Received signal " << signal << ", shutting down..."
            << std::endl;
  g_running = false;
}

/**
 * @brief Data callback class - receive robot sensor data
 *
 * @note Callback functions must be lightweight and cannot perform
 * time-consuming operations
 * - Only perform fast operations such as data copying and validation
 * - Time-consuming operations (database writes, file I/O, network transmission,
 * etc.) must be handled in separate threads
 */
class DataCallback : public IDataCallback {
 public:
  void OnRobotStateData(const RobotState& data) override {
    std::lock_guard<std::mutex> lock(g_state_mtx);
    g_robot_state = data;
  }

  void OnFaultData(const FaultDatas& data) override {
    if (data.empty()) return;
    std::cout << "\n[FAULT] Detected " << data.size()
              << " fault(s):" << std::endl;
    for (const auto& fault : data) {
      std::cout << "  └─ Level: " << static_cast<int>(fault.level)
                << ", Code: " << static_cast<int>(fault.code)
                << ", Message: " << fault.message << std::endl;
    }
  }

  void OnControlLost([[maybe_unused]] const ControlLostInfo& info) override {
    std::cout << "\n[WARN] Control Lost! " << std::endl;
  }

  void OnControlAvailable(
      [[maybe_unused]] const ControlAvailableInfo& info) override {
    std::cout << "\n[INFO] Control Available! " << std::endl;
  }
};

/**
 * @brief Control Callback Class - Receives robot confirmation for control
 * commands
 *
 * After the SDK sends control commands, the robot confirms receipt through this
 * callback
 */
class ControlCallback : public IControlCallback {
 public:
  void OnSoftEmergencyStop(bool on) override {
    std::cout << "[CTRL] ✓ Emergency Stop: " << (on ? "ON" : "OFF")
              << std::endl;
  }

  void OnStandUp() override { std::cout << "[CTRL] ✓ Stand Up" << std::endl; }

  void OnBalanceStandUp() override {
    std::cout << "[CTRL] ✓ Balance Stand Up" << std::endl;
  }

  void OnLieDown() override { std::cout << "[CTRL] ✓ Lie Down" << std::endl; }

  void OnStair() override { std::cout << "[CTRL] ✓ Stair" << std::endl; }

  void OnCrawl() override { std::cout << "[CTRL] ✓ Crawl" << std::endl; }

  void OnCrawlWalk() override {
    std::cout << "[CTRL] ✓ Crawl Walk" << std::endl;
  }

  void OnClimb() override { std::cout << "[CTRL] ✓ Climb" << std::endl; }

  void OnGait() override { std::cout << "[CTRL] ✓ Gait" << std::endl; }

  void OnSlim() override { std::cout << "[CTRL] ✓ Slim" << std::endl; }

  void OnDSB() override { std::cout << "[CTRL] ✓ DSB" << std::endl; }

  void OnPosControl() override {
    std::cout << "[CTRL] ✓ Pos Control" << std::endl;
  }

  void OnSkWalk() override {
    std::cout << "[CTRL] ✓ SameKnee Walk" << std::endl;
  }

  void OnSand() override { std::cout << "[CTRL] ✓ Sand" << std::endl; }

  void OnReverseHeadTail() override {
    std::cout << "[CTRL] ✓ Reverse Head/Tail" << std::endl;
  }

  void OnSpeed(int speed_level) override {
    const char* speed_name[] = {"Stop", "Low", "Medium", "High"};
    std::cout << "[CTRL] ✓ Speed: "
              << (speed_level < 4 ? speed_name[speed_level] : "Invalid") << " ("
              << speed_level << ")" << std::endl;
  }

  void OnLocked() override { std::cout << "[CTRL] ✓ Locked" << std::endl; }

  void OnFrontLight(bool on) override {
    std::cout << "[CTRL] ✓ Front Light: " << (on ? "ON" : "OFF") << std::endl;
  }

  void OnBackLight(bool on) override {
    std::cout << "[CTRL] ✓ Back Light: " << (on ? "ON" : "OFF") << std::endl;
  }

  void OnAutoModeLight(bool on) override {
    std::cout << "[CTRL] ✓ Auto Mode Light: " << (on ? "ON" : "OFF")
              << std::endl;
  }

  void OnObstacleAvoidance(bool on) override {
    std::cout << "[CTRL] ✓ Obstacle Avoidance: " << (on ? "ON" : "OFF")
              << std::endl;
  }

  void OnTakeControlAck(const TakeControlAck& ack) override {
    if (ack.error_code == 0) {
      std::cout << "[CTRL] ✓ Take Control Success" << std::endl;
    } else {
      std::cout << "[CTRL] ✗ Take Control Failed, Reason: " << ack.reason
                << std::endl;
    }
  }
  void OnReleaseControlAck(const ReleaseControlAck& ack) override {
    if (ack.error_code == 0) {
      std::cout << "[CTRL] ✓ Release Control Success" << std::endl;
    } else {
      std::cout << "[CTRL] ✗ Release Control Failed, Reason: " << ack.reason
                << std::endl;
    }
  }

  void OnTakePhotoAck(const TakePhotoAck& ack) override {
    if (ack.error_code == 0) {
      std::cout << "[CTRL] ✓ Take Photo Success, TaskID: " << ack.task_id
                << ", DeviceID: " << ack.device_id << std::endl;
    } else {
      std::cout << "[CTRL] ✗ Take Photo Failed, TaskID: " << ack.task_id
                << ", DeviceID: " << ack.device_id
                << ", ErrorCode: " << ack.error_code
                << ", Reason: " << ack.reason << std::endl;
    }
  }

  void OnSetPeriphPower(const PowerCtrlAck& ack) override {
    std::cout << "[CTRL] ✓ Set Peripheral Power Control: "
              << (ack.enable ? "ON" : "OFF") << std::endl;
  }

  void OnGetPeriphPower(const PowerCtrlAck& ack) override {
    std::cout << "[CTRL] ✓ Get Peripheral Power Control: "
              << (ack.enable ? "ON" : "OFF") << std::endl;
  }

  void OnSetLedAutoMode(const LedAutoModeAck& ack) override {
    std::cout << "[CTRL] ✓ Set LED Auto Mode: "
              << (ack.auto_mode ? "AUTO" : "MANUAL") << std::endl;
  }

  void OnGetLedAutoMode(const LedAutoModeAck& ack) override {
    std::cout << "[CTRL] ✓ Get LED Auto Mode: "
              << (ack.auto_mode ? "AUTO" : "MANUAL") << std::endl;
  }

  void OnSetLedCommand(const LedCommandAck& ack) override {
    std::cout << "[CTRL] ✓ Set LED Command: id=" << static_cast<int>(ack.id)
              << ", effect=" << static_cast<int>(ack.effect) << ", color=("
              << static_cast<int>(ack.color.r) << ", "
              << static_cast<int>(ack.color.g) << ", "
              << static_cast<int>(ack.color.b) << ", "
              << static_cast<int>(ack.color.a) << ")"
              << ", duration_ms=" << ack.duration_ms << std::endl;
  }
};

// ============================================================================
// 键盘输入：终端 raw 模式 + 非阻塞读取（支持方向键）
// ============================================================================
namespace {

using SteadyClock = std::chrono::steady_clock;

/// @brief 主循环节拍（ms），同时是 poll 的等待时间（50 Hz）
constexpr int kLoopTickMs = 20;

/// @brief 长按过程中 Move 指令的重发间隔（ms）
/// @note Move 指令只维持 1s，必须周期重发才能保持持续移动
constexpr int kMoveResendIntervalMs = 100;

/// @brief 停止指令的补发间隔与次数（防止单包丢失）
constexpr int kStopResendIntervalMs = 60;
constexpr int kStopResendCount = 2;

/// @brief 相邻两次按键事件间隔 <= 该值 -> 判定为系统自动重复（长按）
constexpr int kRepeatDetectMs = 120;

/// @brief 长按状态下，超过该时长没有新事件 -> 判定为松开
constexpr int kRepeatReleaseMs = 200;

/// @brief 仅按下一次时，该时长内没有新事件 -> 判定为「点动」，动作到此结束
/// @note 取值需大于终端自动重复的首次延迟（典型 250~660ms），否则长按会被
///       误判为点动而出现顿挫
constexpr int kTapReleaseMs = 700;

/// @brief 目标物理速度（m/s，对应 100% 速度百分比），内部会按 SDK 满量程换算成
///        Move 的比例值
/// @note SDK 文档（Move / SetSpeed）：入参是百分比，实际速度由 SpeedLevel 决定满量程
///   · forward_back：低速 ±1.0 -> ±1.0 m/s，中速 ±2.0 m/s，高速 ±3.0 m/s
///   · left_right ：三档速度下都是 ±1.0 -> ±0.5 m/s
///                    （且中/高速档 |forward_back| > 1.0 时被强制限为 0）
///   也就是说，同样的物理速度，左右平移需要 2 倍于前后的比例值。
///   早期版本左右直接沿用前后向的 0.1，实际只有 0.05 m/s，机器人几乎不动，
///   所以才出现「前后能走、左右不走」。这里改成按 m/s 配置 + 自动换算，
///   前后与左右的物理速度保持一致。
constexpr float kForwardSpeedMps = 0.30f;  // 前进/后退目标线速度 (m/s)
constexpr float kLateralSpeedMps = 0.30f;  // 左右平移目标线速度 (m/s)

/// @brief 左右平移的满量程（比例值 ±1.0 对应的 m/s），三个速度等级下均为 0.5
constexpr float kLateralFullScaleMps = 0.5f;

/// @brief 速度档位（百分比）
constexpr int kSpeedMinPercent = 10;
constexpr int kSpeedMaxPercent = 100;
constexpr int kSpeedStepPercent = 10;
constexpr int kSpeedDefaultPercent = 50;

inline long long ToMs(SteadyClock::duration d) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(d).count();
}

/**
 * @brief 前向满量程（比例值 ±1.0 对应的 m/s），随机器人上报的速度等级变化
 *
 * 速度等级由 4/5/6 键（SetSpeed）切换，机器人会通过 RobotState 上报，
 * 这里读取上报值做换算，保证切换档位后同一百分比对应的物理速度不变。
 */
float ForwardFullScaleMps() {
  SpeedLevel level = SpeedLevel::SPEED_LEVEL_SLOW;
  {
    std::lock_guard<std::mutex> lock(g_state_mtx);
    level = g_robot_state.speed_level;
  }
  switch (level) {
    case SpeedLevel::SPEED_LEVEL_MEDIUM:
      return 2.0f;
    case SpeedLevel::SPEED_LEVEL_HIGH:
      return 3.0f;
    case SpeedLevel::SPEED_LEVEL_SLOW:
    default:
      return 1.0f;  // 低速（未知状态也按低速处理，最保守）
  }
}

/**
 * @brief 终端 raw 模式守卫：构造时关闭行缓冲与回显，析构时自动还原
 *
 * 只有 raw 模式下 getchar/poll 才能逐字符、无回车地收到按键，
 * 这是实现「按下即动、松开即停」的前提。
 */
class TerminalRawMode {
 public:
  TerminalRawMode() {
    if (tcgetattr(STDIN_FILENO, &original_) != 0) {
      std::cerr << "[WARN] stdin is not a terminal, key hold/release detection "
                   "may not work"
                << std::endl;
      return;
    }
    termios raw = original_;
    raw.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO | IEXTEN);
    raw.c_iflag &= ~static_cast<tcflag_t>(IXON | ICRNL | INLCR);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) {
      valid_ = true;
    }
  }

  ~TerminalRawMode() { Restore(); }

  void Restore() {
    if (valid_) {
      tcsetattr(STDIN_FILENO, TCSANOW, &original_);
      valid_ = false;
    }
  }

 private:
  termios original_{};
  bool valid_{false};
};

enum class KeyType { kNone, kChar, kArrowUp, kArrowDown, kArrowLeft, kArrowRight };

struct KeyEvent {
  KeyType type = KeyType::kNone;
  char ch = '\0';
};

/**
 * @brief 按键读取器：把原始字节流解析成按键事件（含 ESC 方向键序列）
 */
class KeyReader {
 public:
  /// @brief 等待并读取一次输入，解析出全部完整按键事件
  void Read(std::vector<KeyEvent>& out, int timeout_ms) {
    // 上一次残留的、无法补全的 ESC 序列（多半是单独按了 ESC 键）直接丢弃
    if (awaiting_more_ && pending_.size() < 3 && !pending_.empty() &&
        static_cast<unsigned char>(pending_[0]) == 0x1b) {
      pending_.erase(0, 1);
    }

    pollfd pfd{STDIN_FILENO, POLLIN, 0};
    const int ret = poll(&pfd, 1, timeout_ms);
    if (ret > 0 && (pfd.revents & POLLIN)) {
      unsigned char buf[64];
      const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
      if (n == 0) {
        eof_ = true;
      } else if (n > 0) {
        for (ssize_t i = 0; i < n; ++i) {
          pending_.push_back(static_cast<char>(buf[i]));
        }
        Parse(out);
      } else if (errno != EINTR && errno != EAGAIN) {
        eof_ = true;
      }
    } else if (ret > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))) {
      eof_ = true;  // stdin 被关闭（如管道结束）
    }

    awaiting_more_ = !pending_.empty();
  }

  bool eof() const { return eof_; }

 private:
  void Parse(std::vector<KeyEvent>& out) {
    std::size_t i = 0;
    while (i < pending_.size()) {
      const unsigned char c = static_cast<unsigned char>(pending_[i]);

      if (c == 0x1b) {  // ESC：可能是方向键序列 ESC [ A/B/C/D
        if (pending_.size() - i < 3) break;  // 不完整，留到下次
        const char a = pending_[i + 1];
        const char b = pending_[i + 2];
        if (a == '[' || a == 'O') {
          KeyType type = KeyType::kNone;
          if (b == 'A') {
            type = KeyType::kArrowUp;
          } else if (b == 'B') {
            type = KeyType::kArrowDown;
          } else if (b == 'C') {
            type = KeyType::kArrowRight;
          } else if (b == 'D') {
            type = KeyType::kArrowLeft;
          }
          if (type != KeyType::kNone) out.push_back({type, '\0'});
          i += 3;  // 其余 ESC 序列（F1、Home 等）直接忽略
          continue;
        }
        ++i;  // 单独的 ESC，丢弃
        continue;
      }

      if (c == '\r' || c == '\n') {
        out.push_back({KeyType::kChar, '\n'});
      } else if (c >= 0x20 && c < 0x7f) {
        out.push_back({KeyType::kChar, static_cast<char>(c)});
      }
      ++i;
    }
    pending_.erase(0, i);
  }

  std::string pending_;       // 尚未解析完的字节
  bool awaiting_more_{false};  // 上一次是否留下未完成的序列
  bool eof_{false};
};

// ============================================================================
// 运动控制器：长按持续移动 / 点按点动 / 速度增减
// ============================================================================
enum class MoveKey : std::size_t {
  kForward = 0,
  kBackward,
  kLeft,
  kRight,
  kCount
};

struct KeyState {
  bool active{false};      // 该方向当前是否处于「按下」状态
  bool continuous{false};  // 是否已识别为长按（收到了自动重复事件）
  SteadyClock::time_point last_event{};  // 最近一次按键事件时间
};

class MotionController {
 public:
  explicit MotionController(SDKClient& client) : client_(client) {
    last_send_ = SteadyClock::now();
    PrintSpeed();
  }

  /// @brief 按键按下（首次按下与系统自动重复都走这里）
  void OnKeyDown(MoveKey key) {
    KeyState& st = states_[static_cast<std::size_t>(key)];
    const auto now = SteadyClock::now();
    const long long gap = ToMs(now - st.last_event);

    if (!st.active) {
      // 全新的按下：从这一刻开始运动，先按「点动」处理，若后续出现自动重复则升级为长按
      st.active = true;
      st.continuous = false;
      std::cout << "[MOVE] " << DirectionName(key) << " 按下" << std::endl;
    } else if (gap <= kRepeatDetectMs) {
      // 事件密集到来，说明是按住不放产生的自动重复
      if (!st.continuous) {
        st.continuous = true;
        std::cout << "[MOVE] " << DirectionName(key) << " 长按持续移动"
                  << std::endl;
      }
    }
    st.last_event = now;
  }

  /// @brief 每个节拍调用：做松开检测、合成速度矢量并按周期下发 Move
  void Update() {
    const auto now = SteadyClock::now();

    // 1. 松开检测：普通终端不上报 key-up，用「事件间隔超时」推断松开
    for (auto& st : states_) {
      if (!st.active) continue;
      const long long gap = ToMs(now - st.last_event);
      const int release_ms = st.continuous ? kRepeatReleaseMs : kTapReleaseMs;
      if (gap > release_ms) {
        st.active = false;
        st.continuous = false;
      }
    }

    // 2. 合成速度矢量（支持组合键，如 W+A 斜向移动）
    //    先把目标物理速度（m/s）按各轴满量程换算成 Move 的比例值：
    //    前后 ±1.0 -> ±(1.0/2.0/3.0) m/s，左右 ±1.0 -> ±0.5 m/s
    const float scale = static_cast<float>(speed_percent_) / 100.0f;
    const float forward_norm = (kForwardSpeedMps * scale) / ForwardFullScaleMps();
    const float lateral_norm = (kLateralSpeedMps * scale) / kLateralFullScaleMps;

    float left_right = 0.0f;
    float forward_back = 0.0f;
    if (states_[static_cast<std::size_t>(MoveKey::kLeft)].active) {
      left_right += lateral_norm;
    }
    if (states_[static_cast<std::size_t>(MoveKey::kRight)].active) {
      left_right -= lateral_norm;
    }
    if (states_[static_cast<std::size_t>(MoveKey::kForward)].active) {
      forward_back += forward_norm;
    }
    if (states_[static_cast<std::size_t>(MoveKey::kBackward)].active) {
      forward_back -= forward_norm;
    }
    left_right = std::clamp(left_right, -1.0f, 1.0f);
    forward_back = std::clamp(forward_back, -1.0f, 1.0f);

    const long long since_send = ToMs(now - last_send_);
    const bool moving = (left_right != 0.0f || forward_back != 0.0f);

    // 3. 下发指令
    if (moving) {
      const bool changed = (left_right != last_left_right_ ||
                            forward_back != last_forward_back_);
      // 方向/速度变化立即下发；方向不变时按周期重发保活（Move 只维持 1s）
      if (changed || since_send >= kMoveResendIntervalMs) {
        if (changed) PrintCommand(left_right, forward_back);
        SendMove(left_right, forward_back, now);
      }
      stop_resend_left_ = kStopResendCount;
    } else if (stop_resend_left_ > 0) {
      // 松开（或方向互斥抵消）后明确下发零速，并补发一次防止丢包
      if (stop_resend_left_ == kStopResendCount ||
          since_send >= kStopResendIntervalMs) {
        SendMove(0.0f, 0.0f, now);
        if (--stop_resend_left_ == 0) {
          std::cout << "[MOVE] 已停止" << std::endl;
        }
      }
    }
  }

  /// @brief 速度增加/减小（delta_percent 为正增、为负减）
  void ChangeSpeed(int delta_percent) {
    int target = speed_percent_ + delta_percent;
    target = (target / kSpeedStepPercent) * kSpeedStepPercent;  // 对齐步进
    target = std::clamp(target, kSpeedMinPercent, kSpeedMaxPercent);

    if (target == speed_percent_) {
      std::cout << "[SPEED] 已到" << (delta_percent > 0 ? "上限" : "下限")
                << "（" << speed_percent_ << "%）" << std::endl;
      return;
    }
    speed_percent_ = target;
    PrintSpeed();
  }

  /// @brief 立即停止所有平移运动并清空按键状态
  void Stop() {
    for (auto& st : states_) {
      st.active = false;
      st.continuous = false;
    }
    SendMove(0.0f, 0.0f, SteadyClock::now());
    stop_resend_left_ = 0;
    std::cout << "[CMD] Stop all motion" << std::endl;
  }

 private:
  static const char* DirectionName(MoveKey key) {
    switch (key) {
      case MoveKey::kForward:
        return "前进(W)";
      case MoveKey::kBackward:
        return "后退(S)";
      case MoveKey::kLeft:
        return "左移(A)";
      case MoveKey::kRight:
        return "右移(D)";
      default:
        return "未知";
    }
  }

  void SendMove(float left_right, float forward_back,
                SteadyClock::time_point now) {
    auto ec = client_.Move(left_right, forward_back, 0.0f);
    if (ec) {
      std::cerr << "[ERROR] Move command rejected: " << ec.message()
                << std::endl;
    }
    last_left_right_ = left_right;
    last_forward_back_ = forward_back;
    last_send_ = now;
  }

  void PrintSpeed() const {
    const float scale = static_cast<float>(speed_percent_) / 100.0f;
    std::cout << "[SPEED] 当前移动速度: " << speed_percent_ << "%"
              << "（前进约 " << std::fixed << std::setprecision(2)
              << kForwardSpeedMps * scale << " m/s，平移约 "
              << kLateralSpeedMps * scale << " m/s）" << std::endl;
  }

  /// @brief 打印实际下发的 Move 比例值（仅在方向/速度变化时打印，便于排查）
  void PrintCommand(float left_right, float forward_back) const {
    std::cout << "[MOVE] Move(lr=" << std::showpos << std::fixed
              << std::setprecision(2) << left_right << ", fb=" << forward_back
              << std::noshowpos << ")  速度 " << speed_percent_ << "%"
              << std::endl;
  }

  SDKClient& client_;
  std::array<KeyState, static_cast<std::size_t>(MoveKey::kCount)> states_{};
  int speed_percent_{kSpeedDefaultPercent};
  SteadyClock::time_point last_send_{};
  float last_left_right_{0.0f};
  float last_forward_back_{0.0f};
  int stop_resend_left_{0};
};

}  // namespace

/**
 * @brief Print robot state information
 */
void PrintRobotState(const RobotState& data) {
  std::cout << "\n========== Robot State ==========" << std::endl;

  // Posture information
  std::cout << "[Pose]" << std::endl;
  std::cout << "  Head Angle: " << std::fixed << std::setprecision(2)
            << data.head_angle << "°" << std::endl;
  std::cout << "  Head Direction: " << static_cast<int>(data.head_direction)
            << std::endl;
  std::cout << "  Motion Status: " << g_motion_status_map.at(data.motion_status)
            << std::endl;
  std::cout << "  Machine Status: "
            << g_machine_status_map.at(data.machine_status) << std::endl;

  // Speed information
  std::cout << "[Speed]" << std::endl;
  std::cout << "  Speed Level: " << g_speed_level_map.at(data.speed_level)
            << std::endl;
  std::cout << "  Linear: " << data.speed.line << " m/s" << std::endl;
  std::cout << "  Translation: " << data.speed.translation << " m/s"
            << std::endl;
  std::cout << "  Angular: " << data.speed.angle << " rad/s" << std::endl;

  // Light status
  std::cout << "[Lights]" << std::endl;
  std::cout << "  Front: "
            << (data.front_fill_light == FillLightStatus::FILL_LIGHT_STATUS_ON
                    ? "ON"
                    : "OFF")
            << ", Back: "
            << (data.back_fill_light == FillLightStatus::FILL_LIGHT_STATUS_ON
                    ? "ON"
                    : "OFF")
            << ", Auto: " << (data.auto_mode_light ? "ON" : "OFF") << std::endl;

  // Safety status
  std::cout << "[Safety]" << std::endl;
  std::cout << "  Obstacle Avoidance: "
            << (data.obstacle_avoidance ? "ON" : "OFF") << std::endl;
  std::cout << "  Charging Pile: "
            << (data.charging_pile_connected ? "CONNECTED" : "DISCONNECTED")
            << std::endl;

  // Emergency stop status
  std::cout << "[Emergency]" << std::endl;
  std::cout << "  Software: "
            << (data.software_emergency_status ==
                        EmergencyStatus::EMERGENCY_STATUS_STOP
                    ? "ACTIVE"
                    : "INACTIVE")
            << ", Hardware: "
            << (data.hardware_emergency_status ==
                        EmergencyStatus::EMERGENCY_STATUS_STOP
                    ? "ACTIVE"
                    : "INACTIVE")
            << std::endl;

  // Battery information
  std::cout << "[Battery]" << std::endl;
  std::cout << "  Battery 1: " << static_cast<int>(data.battery.power1) << "%"
            << ", " << data.battery.voltage1 << "V"
            << ", " << data.battery.current1 << "A"
            << ", " << data.battery.temperature1 << "°C"
            << ", Status: "
            << static_cast<int>(data.battery.power_supply_status1) << std::endl;
  std::cout << "  Battery 2: " << static_cast<int>(data.battery.power2) << "%"
            << ", " << data.battery.voltage2 << "V"
            << ", " << data.battery.current2 << "A"
            << ", " << data.battery.temperature2 << "°C"
            << ", Status: "
            << static_cast<int>(data.battery.power_supply_status2) << std::endl;

  // Odometry information
  std::cout << "[Odometry]" << std::endl;
  std::cout << "  Total Distance: " << data.mile_data << " m" << std::endl;

  std::cout << "[ControlSource:]" << std::endl;
  std::cout << "  Control Source: "
            << (data.control_source == CtrlSource::CTRL_SOURCE_APP   ? "APP"
                : data.control_source == CtrlSource::CTRL_SOURCE_SDK ? "SDK"
                : data.control_source == CtrlSource::CTRL_SOURCE_OTHER
                    ? "OTHER"
                    : "UNKNOWN")
            << std::endl;

  std::cout << "[Joint Temperature]" << std::endl;
  std::cout << "  Joint Temperatures: " << std::endl;
  for (const auto& [joint, temp] : data.joint_temps) {
    std::cout << "    " << joint << ": " << temp << "°C" << std::endl;
  }

  std::cout << "================================\n" << std::endl;
}

// Command handler function type
using CommandHandler = std::function<void(SDKClient&)>;

void SendTakePhoto(SDKClient& client, PhotoDeviceId device_id) {
  TakePhotoCmd cmd;
  cmd.task_id = g_photo_task_id.fetch_add(1);
  cmd.device_id = static_cast<uint32_t>(device_id);

  const char* device_name =
      (device_id == PhotoDeviceId::FRONT) ? "front" : "back";
  auto err = client.TakePhoto(cmd, 0,
                              [task_id = cmd.task_id, device_name](
                                  const std::error_code& ec, std::size_t) {
                                if (ec) {
                                  std::cerr
                                      << "[ERROR] TakePhoto " << device_name
                                      << " command failed, TaskID: " << task_id
                                      << ", Error: " << ec.message()
                                      << std::endl;
                                }
                              });
  if (err) {
    std::cerr << "[ERROR] TakePhoto " << device_name
              << " command rejected, TaskID: " << cmd.task_id
              << ", Error: " << err.message() << std::endl;
    return;
  }

  std::cout << "[CMD] Take photo " << device_name << ", TaskID: " << cmd.task_id
            << std::endl;
}

/**
 * @brief Print control help information
 */
void PrintHelp() {
  std::cout << "\n========== Control Commands ==========" << std::endl;
  std::cout << "[Move]     W/A/S/D: 点按=点动一步  长按=对应方向持续移动  松开=停止"
            << std::endl;
  std::cout << "[Tip]      按住方向键时按 O，可看 Speed.line / Speed.translation "
               "反馈确认机器人是否在动"
            << std::endl;
  std::cout << "[SpeedAdj] ↑/↓ 或 < / >: 移动速度 ±10% (10%~100%，当前档位随操作提示)"
            << std::endl;
  std::cout << "[Gear]     4:Low  5:Medium  6:High  (SDK 内置速度等级/限幅)"
            << std::endl;
  std::cout << "[Turn]     L:Left  R:Right  P:Stop  Space:Stop" << std::endl;
  std::cout << "[PosMove]  +:Z+  -:Z- " << std::endl;
  std::cout << "[Roll]     7:Left roll  8:Right roll" << std::endl;
  std::cout << "[Head]     9:Look Left  0:Look Up" << std::endl;
  std::cout << "[Pose]     1:BalanceStandUp  2:CrawlWalk  3:Stair  Z:Stand  "
               "X:Crawl  C:Lie  G:Gait  J:Climb  K:Slim  U:PosControl  /:SkWalk"
               "  ;:Sand"
            << std::endl;
  std::cout << "[Light]    F:Front  B:Back  N:Auto" << std::endl;
  std::cout << "[LED]      Shift+N:AutoMode  =:GetAuto  {:BlinkOrange  }:Off"
            << std::endl;
  std::cout << "[Safety]   I:ObstacleAvoidance" << std::endl;
  std::cout << "[Photo]    [:Front Camera  ]:Back Camera" << std::endl;
  std::cout << "[System]   E:E-Stop  M:Lock  V:Reverse Head/Tail" << std::endl;
  std::cout << "[Control]  T:TakeControl Y:ReleaseControl Space:Stop  O:Status "
               " H:Help  Q:Quit"
            << std::endl;
  std::cout << "[PowerCtrl] ,:Set M1_12V  .:Get M1_12V" << std::endl;
  std::cout << "======================================\n" << std::endl;
}

/**
 * @brief Create keyboard command handler mapping table
 * @param sdk_client SDK client reference
 * @param motion Motion controller (for stop commands and speed keys)
 * @return Command mapping table
 *
 * @note W/A/S/D 不再放进本表：它们由 MotionController 处理，
 *       以便实现「长按持续 / 点按点动 / 松开停止」。
 */
std::map<char, CommandHandler> CreateCommandTable(SDKClient& sdk_client,
                                                  MotionController& motion) {
  return {
      // ============ Posture Control ============
      {'1', [](SDKClient& client) { client.BalanceStandUp(); }},
      {'2', [](SDKClient& client) { client.CrawlWalk(); }},
      {'3', [](SDKClient& client) { client.Stair(); }},

      // ============ Speed Level Control ============
      {'4', [](SDKClient& client) { client.SetSpeed(1); }},  // Low
      {'5', [](SDKClient& client) { client.SetSpeed(2); }},  // Medium
      {'6', [](SDKClient& client) { client.SetSpeed(3); }},  // High

      // ============ BalanceStandUp Operations ============
      {'7', [](SDKClient& client) { client.Turn(1); }},  // Left roll
      {'8', [](SDKClient& client) { client.Turn(2); }},  // Right roll
      {'9',
       [](SDKClient& client) { client.ControlHead(0.5, 0.0); }},  // Left peek
      {'0',
       [](SDKClient& client) { client.ControlHead(0.0, 0.5); }},  // Look up

      // ============ Turn Control ============
      {'l',
       [](SDKClient& client) { client.Move(0.0, 0.0, 0.1); }},  // Left turn
      {'r',
       [](SDKClient& client) { client.Move(0.0, 0.0, -0.1); }},  // Right turn

      // ============ Posture Control ============
      {'z', [](SDKClient& client) { client.StandUp(); }},  // Stand
      {'x', [](SDKClient& client) { client.Crawl(); }},    // Crawl
      {'c', [](SDKClient& client) { client.LieDown(); }},  // Lie down
      {'v',
       [](SDKClient& client) { client.ReverseHeadTail(); }},  // Toggle head
      {'g', [](SDKClient& client) { client.Gait(); }},        // Gait
      {'j', [](SDKClient& client) { client.Climb(); }},       // Climb
      {'k', [](SDKClient& client) { client.Slim(); }},        // Slim
      {'u', [](SDKClient& client) { client.PosControl(); }},  // PosControl
      {'/', [](SDKClient& client) { client.SkWalk(); }},      // SkWalk
      {';', [](SDKClient& client) { client.Sand(); }},        // Sand

      {'+',
       [](SDKClient& client) {
         PosControlCmd cmd{0.0, 0.0, 0.2, 0.0, 0.0, 0.0};
         client.PosMove(cmd);
       }},
      {'-',
       [](SDKClient& client) {
         PosControlCmd cmd{0.0, 0.0, -0.2, 0.0, 0.0, 0.0};
         client.PosMove(cmd);
       }},
      {',',
       [](SDKClient& client) {
         PowerCtrlCfg cfg{PeripheralPower::M1_12V, !g_robot_m1_12v.load()};
         g_robot_m1_12v = !g_robot_m1_12v.load();
         client.SetPeriphPower(cfg);
       }},
      {'.',
       [](SDKClient& client) {
         PowerCtrlCfg cfg{PeripheralPower::M1_12V};
         client.GetPeriphPower(cfg);
       }},

      // ============ Speed Adjust (新增功能按键) ============
      // 移动速度 ±10%，范围 10%~100%；方向键 ↑/↓ 同样可用
      {'<', [&motion](SDKClient&) { motion.ChangeSpeed(-kSpeedStepPercent); }},
      {'>', [&motion](SDKClient&) { motion.ChangeSpeed(kSpeedStepPercent); }},

      // ============ Control Authority Management ============
      {'t', [](SDKClient& client) { client.TakeControl(); }},  // Take control
      {'y',
       [](SDKClient& client) { client.ReleaseControl(); }},  // Release control

      // ============ Light Control ============
      {'f',
       [](SDKClient& client) {  // Front fill light
         bool new_state = !g_front_light_on.load();
         g_front_light_on = new_state;
         auto err = client.FrontLight(
             new_state, 0, [](const std::error_code& ec, std::size_t) {
               if (ec) {
                 std::cerr << "[ERROR] FrontLight command failed: "
                           << ec.message() << std::endl;
               }
             });

       }},
      {'b',
       [](SDKClient& client) {  // Back fill light
         bool new_state = !g_back_light_on.load();
         g_back_light_on = new_state;
         auto err = client.BackLight(
             new_state, 0, [](const std::error_code& ec, std::size_t) {
               if (ec) {
                 std::cerr << "[ERROR] BackLight command failed: "
                           << ec.message() << std::endl;
               }
             });
       }},
      {'n',
       [](SDKClient& client) {  // Auto mode light
         bool new_state = !g_auto_mode_light_on.load();
         g_auto_mode_light_on = new_state;
         client.AutoModeLight(new_state);
       }},
      {'N',
       [](SDKClient& client) {  // LED auto/manual mode
         bool new_state = !g_led_auto_mode_on.load();
         g_led_auto_mode_on = new_state;
         auto err = client.SetLedAutoMode(
             new_state, 0, [](const std::error_code& ec, std::size_t) {
               if (ec) {
                 std::cerr << "[ERROR] SetLedAutoMode command failed: "
                           << ec.message() << std::endl;
               }
             });
         if (err) {
           std::cerr << "[ERROR] SetLedAutoMode command rejected: "
                     << err.message() << std::endl;
         }
       }},
      {'=',
       [](SDKClient& client) {  // Get LED auto/manual mode
         auto err = client.GetLedAutoMode(
             0, [](const std::error_code& ec, std::size_t) {
               if (ec) {
                 std::cerr << "[ERROR] GetLedAutoMode command failed: "
                           << ec.message() << std::endl;
               }
             });
         if (err) {
           std::cerr << "[ERROR] GetLedAutoMode command rejected: "
                     << err.message() << std::endl;
         }
       }},
      {'{',
       [](SDKClient& client) {  // LED blink orange
         LedCommand cmd{LedId::ALL, LedEffect::BLINK, {255, 128, 0, 255}, 1000};
         auto err = client.SetLedCommand(
             cmd, 0, [](const std::error_code& ec, std::size_t) {
               if (ec) {
                 std::cerr << "[ERROR] SetLedCommand blink failed: "
                           << ec.message() << std::endl;
               }
             });
         if (err) {
           std::cerr << "[ERROR] SetLedCommand blink rejected: "
                     << err.message() << std::endl;
         }
       }},
      {'}',
       [](SDKClient& client) {  // LED off
         LedCommand cmd{LedId::ALL, LedEffect::OFF, {0, 0, 0, 255}, 0};
         auto err = client.SetLedCommand(
             cmd, 0, [](const std::error_code& ec, std::size_t) {
               if (ec) {
                 std::cerr << "[ERROR] SetLedCommand off failed: "
                           << ec.message() << std::endl;
               }
             });
         if (err) {
           std::cerr << "[ERROR] SetLedCommand off rejected: " << err.message()
                     << std::endl;
         }
       }},

      // ============ Safety Test ============
      {'i',
       [](SDKClient& client) {  // Obstacle avoidance
         bool new_state = !g_obstacle_avoidance_on.load();
         g_obstacle_avoidance_on = new_state;
         auto err = client.ObstacleAvoidance(
             new_state, 0, [](const std::error_code& ec, std::size_t) {
               if (ec) {
                 std::cerr << "[ERROR] ObstacleAvoidance command failed: "
                           << ec.message() << std::endl;
               }
             });
         if (err) {
           std::cerr << "[ERROR] ObstacleAvoidance command rejected: "
                     << err.message() << std::endl;
         }
       }},

      // ============ Photo Test ============
      {'[',
       [](SDKClient& client) { SendTakePhoto(client, PhotoDeviceId::FRONT); }},
      {']',
       [](SDKClient& client) { SendTakePhoto(client, PhotoDeviceId::BACK); }},

      // ============ System Control ============
      {'e',
       [](SDKClient& client) {  // Emergency stop
         bool new_state = !g_estop_on.load();
         g_estop_on = new_state;
         client.SoftEmergencyStop(new_state);
       }},
      {'m', [](SDKClient& client) { client.Locked(); }},  // Lock

      // ============ Stop and Status ============
      {' ',
       [&motion](SDKClient& client) {  // Stop all motion
         motion.Stop();
         client.Turn(0);
         client.ControlHead(0.0, 0.0);
       }},
      {'p',
       [&motion](SDKClient& client) {  // Stop all motion
         motion.Stop();
         client.Turn(0);
         client.ControlHead(0.0, 0.0);
       }},
      {'o',
       [](SDKClient& client) {  // Print status
         std::lock_guard<std::mutex> lock(g_state_mtx);
         PrintRobotState(g_robot_state);
       }},
      {'h', [](SDKClient& client) { PrintHelp(); }},  // Help

      // ============ Others ============
      {'\n', [](SDKClient& client) {}},  // Enter (no-op
  };
}

int main(int argc, char* argv[]) {
  // Install signal handlers
  std::signal(SIGINT, SignalHandler);
  std::signal(SIGTERM, SignalHandler);

  // Parse command line arguments
  if (argc < 3) {
    std::cerr << "Usage: " << argv[0] << " <ip> <port>" << std::endl;
    std::cerr << "Example: " << argv[0] << " 192.168.234.1 8082" << std::endl;
    return EXIT_FAILURE;
  }

  const std::string ip = argv[1];
  const std::string port = argv[2];

  std::cout << "========================================" << std::endl;
  std::cout << "  Robot SDK Interactive Control Demo" << std::endl;
  std::cout << "========================================" << std::endl;
  std::cout << "Target: " << ip << ":" << port << std::endl;
  std::cout << "========================================\n" << std::endl;

  // Initialize SDK client
  SDKClient sdk_client;

  std::cout << "[INFO] SDK Version: " << sdk_client.Version() << std::endl;
  std::cout << "[INFO] Protocol Version: " << sdk_client.ProtocolVersion()
            << "\n"
            << std::endl;

  // Set callbacks
  auto data_cb = std::make_shared<DataCallback>();
  auto ctrl_cb = std::make_shared<ControlCallback>();
  sdk_client.SetDataCallback(data_cb);
  sdk_client.SetControlCallback(ctrl_cb);

  // Asynchronous connection to robot
  std::cout << "[INIT] Connecting to robot..." << std::endl;
  {
    std::unique_lock<std::mutex> lock(g_connect_mtx);
    sdk_client.Connect(ip, port, false, [](const std::error_code& ec) {
      std::unique_lock<std::mutex> lock(g_connect_mtx);
      if (ec) {
        std::cerr << "[ERROR] Connect failed: " << ec.message() << std::endl;
      } else {
        std::cout << "[INIT] ✓ Connected successfully" << std::endl;
      }
      g_connect_cv.notify_one();
    });

    // Wait for connection to complete
    auto status = g_connect_cv.wait_for(lock, std::chrono::seconds(10));
    if (status == std::cv_status::timeout) {
      std::cerr << "[ERROR] Connection timeout" << std::endl;
      return EXIT_FAILURE;
    }
  }

  // Check connection status
  if (sdk_client.GetConnectionState() != ConnectionState::CONNECTED) {
    std::cerr << "[ERROR] Not connected. State: "
              << static_cast<int>(sdk_client.GetConnectionState()) << std::endl;
    return EXIT_FAILURE;
  }

  // Get system version
  std::cout << "[INFO] System Version: " << sdk_client.SystemVersion() << "\n"
            << std::endl;

  // 终端切到 raw 模式，才能逐字符实时响应按下/松开（退出时自动还原）
  TerminalRawMode raw_mode;

  // Print control help
  PrintHelp();

  // Create motion controller and command mapping table
  MotionController motion(sdk_client);
  auto command_table = CreateCommandTable(sdk_client, motion);
  KeyReader key_reader;
  std::vector<KeyEvent> events;

  // Main control loop
  std::cout << "[READY] Waiting for commands...\n" << std::endl;
  while (g_running) {
    // 1. 非阻塞读取键盘（最多等待一个节拍）
    events.clear();
    key_reader.Read(events, kLoopTickMs);
    if (key_reader.eof()) {
      std::cout << "[WARN] Stdin closed, exiting" << std::endl;
      break;
    }

    // 2. 处理按键
    for (const auto& event : events) {
      if (event.type == KeyType::kArrowUp) {
        motion.ChangeSpeed(kSpeedStepPercent);  // ↑ 增速
        continue;
      }
      if (event.type == KeyType::kArrowDown) {
        motion.ChangeSpeed(-kSpeedStepPercent);  // ↓ 减速
        continue;
      }
      if (event.type != KeyType::kChar) continue;

      const char c = event.ch;

      // Quit command
      if (c == 'q' || c == 'Q') {
        std::cout << "[INFO] Quit command received" << std::endl;
        g_running = false;
        break;
      }

      // 方向键：交给运动控制器（长按持续 / 点按点动）
      switch (c) {
        case 'w':
        case 'W':
          motion.OnKeyDown(MoveKey::kForward);
          continue;
        case 's':
        case 'S':
          motion.OnKeyDown(MoveKey::kBackward);
          continue;
        case 'a':
        case 'A':
          motion.OnKeyDown(MoveKey::kLeft);
          continue;
        case 'd':
        case 'D':
          motion.OnKeyDown(MoveKey::kRight);
          continue;
        default:
          break;
      }

      // 速度增减的符号键别名（部分终端/键盘布局下 ↑/↓ 不便输入）
      if (c == '<') {
        motion.ChangeSpeed(-kSpeedStepPercent);
        continue;
      }
      if (c == '>') {
        motion.ChangeSpeed(kSpeedStepPercent);
        continue;
      }

      // Find and execute command
      auto it = command_table.find(c);
      if (it != command_table.end()) {
        try {
          it->second(sdk_client);
        } catch (const std::exception& e) {
          std::cerr << "[ERROR] Command execution failed: " << e.what()
                    << std::endl;
        }
      } else if (c != '\n') {
        // Unrecognized command (ignore newline)
        std::cout << "[WARN] Unknown command: '" << c << "' (Press H for help)"
                  << std::endl;
      }
    }
    if (!g_running) break;

    // 3. 运动状态机：松开检测 + 速度合成 + 周期下发 Move
    motion.Update();
  }

  // 退出前确保机器人停下，并还原终端
  motion.Stop();
  raw_mode.Restore();

  // Clean up and exit
  std::cout << "\n[SHUTDOWN] Disconnecting..." << std::endl;
  {
    std::unique_lock<std::mutex> lock(g_connect_mtx);
    sdk_client.Disconnect(false, [](const std::error_code& ec) {
      std::unique_lock<std::mutex> lock(g_connect_mtx);
      if (ec) {
        std::cerr << "[ERROR] Disconnect failed: " << ec.message() << std::endl;
      } else {
        std::cout << "[SHUTDOWN] ✓ Disconnected" << std::endl;
      }
      g_connect_cv.notify_one();
    });

    auto status = g_connect_cv.wait_for(lock, std::chrono::seconds(3));
    if (status == std::cv_status::timeout) {
      std::cerr << "[WARN] Disconnect timeout" << std::endl;
    }
  }

  std::cout << "[SHUTDOWN] ✓ Exited cleanly" << std::endl;
  return EXIT_SUCCESS;
}
