#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <rclcpp/rclcpp.hpp>
#include <gravis_interfaces/msg/drive_command.hpp>
#include <gravis_interfaces/msg/robot_status.hpp>
#include <gravis_interfaces/srv/set_camera_aim.hpp>
#include <gravis_interfaces/srv/set_lights.hpp>

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
using Drive = gravis_interfaces::msg::DriveCommand;
using Status = gravis_interfaces::msg::RobotStatus;
using Aim = gravis_interfaces::srv::SetCameraAim;
using Lights = gravis_interfaces::srv::SetLights;
using Rgb = std::array<uint8_t, 3>;
using CameraTarget = std::array<uint16_t, 2>;

constexpr auto poll_period = 3s;
constexpr auto reply_timeout = 750ms;
constexpr auto camera_retry = 120ms;
constexpr auto stale_after = 6s;
constexpr auto renewal = 100ms;
constexpr auto lease_limit = 300ms;
constexpr std::size_t line_limit = 160;
constexpr std::size_t queue_limit = 16;
constexpr std::array<std::string_view, 5> directions{"", "forward", "backward", "left", "right"};
constexpr std::string_view camera_prefix = "servo:camera:";

int64_t ns(Time time)
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count();
}

bool preset(uint8_t pwm)
{
  return pwm == 50 || pwm == 100 || pwm == 150 || pwm == 200 || pwm == 255;
}

bool number(std::string_view text, float & result)
{
  const std::string value(text);
  char * end = nullptr;
  errno = 0;
  result = std::strtof(value.c_str(), &end);
  return end != value.c_str() && *end == '\0' && errno == 0 && std::isfinite(result);
}

std::string strip(std::string_view side, const Rgb & rgb)
{
  return "lights:" + std::string(side) + ":" + std::to_string(rgb[0]) + ":" +
    std::to_string(rgb[1]) + ":" + std::to_string(rgb[2]);
}

std::string camera_command(const CameraTarget & target)
{
  // Fixed-width fields let the controller reject a frame with dropped bytes.
  const auto padded = [](uint16_t angle) {return std::to_string(1000 + angle).substr(1);};
  return std::string(camera_prefix) + padded(target[0]) + ":" + padded(target[1]);
}

struct Sample
{
  Time observed{};
  bool failed = true;

  uint8_t state(Time now) const
  {
    if (observed == Time{}) {
      return Status::UNAVAILABLE;
    }
    return failed || now - observed >= stale_after ? Status::SAMPLE_STALE : Status::FRESH;
  }
};

struct ServoAxis
{
  std::optional<uint16_t> requested;
  uint16_t wire_angle = 90;
};

class Driver final : public rclcpp::Node
{
public:
  Driver() : Node("gravis_driver")
  {
    device_ = declare_parameter<std::string>("serial_device", "/dev/ttyUSB0");
    const auto settle_ms = declare_parameter<int>("serial_settle_ms", 6000);
    if (settle_ms < 0 || settle_ms > 30000) {
      throw std::invalid_argument("serial_settle_ms must be between 0 and 30000");
    }
    settle_ = std::chrono::milliseconds(settle_ms);
    status_.drive_enabled = declare_parameter<bool>("drive_enabled", false);
    status_.yaw_min = angle("yaw_min", 90);
    status_.yaw_max = angle("yaw_max", 90);
    status_.yaw_center = angle("yaw_center", 90);
    status_.pitch_min = angle("pitch_min", 90);
    status_.pitch_max = angle("pitch_max", 90);
    status_.pitch_center = angle("pitch_center", 90);
    if (status_.yaw_min > status_.yaw_center || status_.yaw_center > status_.yaw_max ||
      status_.pitch_min > status_.pitch_center || status_.pitch_center > status_.pitch_max)
    {
      throw std::invalid_argument("Camera center must be within the configured limits");
    }
    status_.yaw_left_step = step("yaw_left_step", 10);
    status_.pitch_up_step = step("pitch_up_step", -10);
    legacy_servo_sweep_ = declare_parameter<bool>("legacy_servo_sweep", false);
    status_.supported_animations = declare_parameter<std::vector<std::string>>(
      "supported_animations", {"off"});
    const std::array<std::string_view, 6> known_animations{
      "off", "blink_left", "blink_right", "blink_all", "police", "wave"};
    for (const auto & animation : status_.supported_animations) {
      if (std::find(known_animations.begin(), known_animations.end(), animation) ==
        known_animations.end())
      {
        throw std::invalid_argument("Unsupported lighting animation parameter: " + animation);
      }
    }
    auto & animations = status_.supported_animations;
    animations.erase(std::remove(animations.begin(), animations.end(), "off"), animations.end());
    status_.requested_pwm = 50;
    status_.requested_yaw = status_.yaw_center;
    status_.requested_pitch = status_.pitch_center;
    status_.link = Status::DISCONNECTED;
    change_generation();

    status_pub_ = create_publisher<Status>("/gravis/status", rclcpp::QoS(1).transient_local());
    drive_sub_ = create_subscription<Drive>(
      "/gravis/drive", rclcpp::QoS(16),
      [this](const Drive & cmd) { drive(cmd); });
    aim_srv_ = create_service<Aim>(
      "/gravis/set_camera_aim",
      [this](const Aim::Request::SharedPtr request, Aim::Response::SharedPtr response) {
        aim(*request, *response);
      });
    lights_srv_ = create_service<Lights>(
      "/gravis/set_lights",
      [this](const Lights::Request::SharedPtr request, Lights::Response::SharedPtr response) {
        response->accepted = lights(*request);
      });
    io_timer_ = create_wall_timer(10ms, [this] { tick(); });
    status_timer_ = create_wall_timer(100ms, [this] { publish_status(); });
  }

  ~Driver() override
  {
    if (fd_ >= 0) {
      // Resynchronize an incomplete frame before issuing a best-effort shutdown stop.
      constexpr char stop[] = "!\nmotor:stop\n";
      const auto written = ::write(fd_, stop, sizeof(stop) - 1);
      (void)written;
      close_port();
    }
  }

private:
  enum class Query { none, battery, dht };
  enum class Frame { regular, stop, drive_speed, drive_direction, battery, dht, yaw, pitch, camera };

  uint16_t angle(const std::string & name, int initial)
  {
    const int value = declare_parameter<int>(name, initial);
    if (value < 0 || value > 180) {
      throw std::invalid_argument(name + " must be between 0 and 180");
    }
    return static_cast<uint16_t>(value);
  }

  int8_t step(const std::string & name, int initial)
  {
    const int value = declare_parameter<int>(name, initial);
    if (value == 0 || value < -10 || value > 10) {
      throw std::invalid_argument(name + " must be between -10 and 10 and nonzero");
    }
    return static_cast<int8_t>(value);
  }

  void change_generation()
  {
    status_.generation = random_();
    retired_hold_ = 0;
  }

  void close_port()
  {
    ioctl(fd_, TIOCNXCL);
    ::close(fd_);
    fd_ = -1;
  }

  void disconnect(Time now)
  {
    close_port();
    next_open_ = now + 500ms;
    status_.link = Status::DISCONNECTED;
    stop_drive();
    change_generation();
    target_frames_.clear();
    output_.clear();
    output_offset_ = 0;
    input_.clear();
    discard_line_ = false;
    query_ = Query::none;
    yaw_ = {};
    pitch_ = {};
    next_servo_ = {};
    camera_pwm_ = false;
    refresh_camera_ = false;
    pending_camera_.reset();
    battery_.failed = true;
    dht_.failed = true;
    status_.aim_requested = false;
    status_.lights_requested = false;
    status_.requested_animation.clear();
  }

  void open_port(Time now)
  {
    next_open_ = now + 500ms;
    const int candidate = ::open(device_.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (candidate < 0) {
      return;
    }

    termios settings{};
    if (flock(candidate, LOCK_EX | LOCK_NB) != 0 || tcgetattr(candidate, &settings) != 0) {
      ::close(candidate);
      return;
    }
    cfmakeraw(&settings);
    settings.c_cflag |= CLOCAL | CREAD;
    settings.c_cflag &= ~CRTSCTS;
    settings.c_cc[VMIN] = 1;
    settings.c_cc[VTIME] = 0;
    if (cfsetispeed(&settings, B115200) != 0 || cfsetospeed(&settings, B115200) != 0 ||
      tcsetattr(candidate, TCSANOW, &settings) != 0 || ioctl(candidate, TIOCEXCL) != 0)
    {
      ::close(candidate);
      return;
    }
    tcflush(candidate, TCIOFLUSH);
    fd_ = candidate;
    status_.link = Status::SYNCING;
    status_.battery_low = false;
    status_.last_reply.clear();
    last_good_reply_ = Time{};
    next_battery_ = now + settle_;
    next_dht_ = next_battery_ + 100ms;
    stop_drive();
    startup_stop_at_ = next_battery_;
    RCLCPP_INFO(get_logger(), "Opened %s at 115200 baud", device_.c_str());
  }

  void stop_drive()
  {
    retired_hold_ = std::max(retired_hold_, hold_);
    hold_ = 0;
    status_.drive_held = false;
    status_.requested_direction = 0;
    pending_stop_ = true;
    sent_pwm_ = 0;
    if (output_offset_ == 0 &&
      (frame_ == Frame::drive_speed || frame_ == Frame::drive_direction))
    {
      output_.clear();
    }
  }

  void drive(const Drive & cmd)
  {
    if (cmd.generation != status_.generation) {
      return;
    }
    if (cmd.action == Drive::STOP) {
      retired_hold_ = std::max(retired_hold_, cmd.hold_id);
      stop_drive();
      return;
    }
    const auto now = Clock::now();
    if (!status_.drive_enabled || status_.link != Status::READY || status_.battery_low ||
      !preset(cmd.pwm) || cmd.direction == 0 || cmd.direction >= directions.size() ||
      cmd.expires_ns <= ns(now) || cmd.expires_ns > ns(now + lease_limit) ||
      cmd.hold_id <= retired_hold_)
    {
      return;
    }
    if (hold_ != 0 && ns(now) >= lease_expires_ns_) {
      stop_drive();
    }
    if (cmd.action == Drive::PRESS && hold_ == 0 && cmd.hold_id > retired_hold_) {
      hold_ = cmd.hold_id;
      status_.drive_held = true;
      next_drive_ = now;
    } else if (cmd.action != Drive::RENEW || hold_ != cmd.hold_id ||
      cmd.expires_ns <= lease_expires_ns_ || cmd.direction != status_.requested_direction)
    {
      return;
    }
    if (cmd.pwm != status_.requested_pwm) {
      next_drive_ = now;
    }
    status_.requested_direction = cmd.direction;
    status_.requested_pwm = cmd.pwm;
    lease_expires_ns_ = cmd.expires_ns;
  }

  void aim(const Aim::Request & request, Aim::Response & response)
  {
    response.yaw = std::clamp(request.yaw, status_.yaw_min, status_.yaw_max);
    response.pitch = std::clamp(request.pitch, status_.pitch_min, status_.pitch_max);
    if (status_.link != Status::READY) {
      return;
    }
    refresh_camera_ = camera_pwm_ && !pending_camera_ &&
      yaw_.requested == response.yaw && pitch_.requested == response.pitch;
    status_.aim_requested = true;
    status_.requested_yaw = response.yaw;
    status_.requested_pitch = response.pitch;
    response.accepted = true;
  }

  bool lights(const Lights::Request & request)
  {
    if (status_.link != Status::READY || target_frames_.size() > queue_limit - 4) {
      return false;
    }
    if (request.action == Lights::Request::START_ANIMATION) {
      const auto & allowed = status_.supported_animations;
      if (std::find(allowed.begin(), allowed.end(), request.animation) == allowed.end()) {
        return false;
      }
      if (!status_.requested_animation.empty()) {
        target_frames_.push_back("lights:animation:off");
      }
      target_frames_.push_back("lights:animation:" + request.animation);
      status_.requested_animation = request.animation;
      return true;
    }
    if (request.action < Lights::Request::SET_FRONT ||
      request.action > Lights::Request::STOP_ANIMATION)
    {
      return false;
    }
    if (request.action == Lights::Request::ALL_OFF || !status_.requested_animation.empty()) {
      target_frames_.push_back("lights:animation:off");
      status_.requested_animation.clear();
    }
    switch (request.action) {
      case Lights::Request::SET_FRONT:
        status_.requested_front = request.rgb;
        target_frames_.push_back(strip("front", request.rgb));
        break;
      case Lights::Request::SET_REAR:
        status_.requested_rear = request.rgb;
        target_frames_.push_back(strip("back", request.rgb));
        break;
      case Lights::Request::ON:
      case Lights::Request::ALL_OFF:
        status_.requested_front = request.action == Lights::Request::ON ? Rgb{255, 255, 255} : Rgb{};
        status_.requested_rear = request.action == Lights::Request::ON ? Rgb{255, 0, 0} : Rgb{};
        target_frames_.push_back(strip("front", status_.requested_front));
        target_frames_.push_back(strip("back", status_.requested_rear));
        break;
      default:
        return true;
    }
    status_.lights_requested = true;
    return true;
  }

  void read_lines(Time now)
  {
    std::array<char, 512> buffer{};
    const auto count = ::read(fd_, buffer.data(), buffer.size());
    if (count == 0 || (count < 0 && errno != EAGAIN && errno != EINTR)) {
      disconnect(now);
      return;
    }
    for (ssize_t i = 0; i < count; ++i) {
      const char ch = buffer[i];
      if (ch == '\n') {
        if (!discard_line_ && !input_.empty()) {
          parse(input_, now);
        }
        input_.clear();
        discard_line_ = false;
      } else if (ch != '\r' && !discard_line_) {
        if (input_.size() == line_limit || ch < ' ' || ch > '~') {
          discard_line_ = true;
        } else {
          input_ += ch;
        }
      }
    }
  }

  void parse(std::string_view line, Time now)
  {
    constexpr std::string_view battery_label = "Battery Voltage:";
    constexpr std::string_view humidity_label = "humidity:";
    constexpr std::string_view separator = "%|temperature:";
    if (line == "CAMERA_PWM_V1") {
      if (!camera_pwm_) {
        camera_pwm_ = true;
        yaw_.requested.reset();
        pitch_.requested.reset();
        RCLCPP_INFO(get_logger(), "Mega hardware PWM camera control available");
      }
      return;
    }
    if (pending_camera_ && line.substr(0, camera_prefix.size()) == camera_prefix &&
      line == camera_command(*pending_camera_))
    {
      const auto [yaw, pitch] = *pending_camera_;
      yaw_.requested = yaw;
      pitch_.requested = pitch;
      pending_camera_.reset();
      status_.last_reply = line;
      return;
    }
    if (line == "BATTERY_LOW") {
      status_.last_reply = line;
      status_.battery_low = true;
      stop_drive();
      return;
    }
    if (line.substr(0, battery_label.size()) == battery_label) {
      status_.last_reply = line;
      const auto value = line.substr(battery_label.size());
      float voltage = 0;
      const bool valid = number(value, voltage) && voltage >= 0 && voltage <= 30;
      if (query_ == Query::battery && now < query_deadline_) {
        query_ = Query::none;
        battery_.failed = !valid;
        if (valid) {
          battery_.observed = now;
          status_.battery_voltage = voltage;
          last_good_reply_ = now;
          status_.link = Status::READY;
        }
      }
      return;
    }
    if (line.substr(0, humidity_label.size()) == humidity_label ||
      line == "Failed to read from DHT sensor!")
    {
      status_.last_reply = line;
      const auto split = line.find(separator);
      float humidity = 0;
      float temperature = 0;
      const bool valid = split != std::string_view::npos && line.back() == 'c' &&
        split >= humidity_label.size() &&
        number(line.substr(humidity_label.size(), split - humidity_label.size()), humidity) &&
        number(line.substr(split + separator.size(), line.size() - split - separator.size() - 1),
        temperature) && humidity >= 0 && humidity <= 100 && temperature >= -40 && temperature <= 80;
      if (query_ == Query::dht && now < query_deadline_) {
        query_ = Query::none;
        dht_.failed = !valid;
        if (valid) {
          dht_.observed = now;
          status_.humidity = humidity;
          status_.temperature = temperature;
        }
      }
      return;
    }
    // Firmware echoes and ACKs are observations only. Some ACKs precede actuation.
    status_.last_reply = line;
  }

  void set_frame(std::string line, Frame frame)
  {
    output_ = std::move(line) + '\n';
    output_offset_ = 0;
    frame_ = frame;
  }

  void set_servo_frame(
    Frame frame, const ServoAxis & axis, uint16_t requested, uint16_t minimum, uint16_t maximum)
  {
    frame_servo_request_ = requested;
    frame_servo_angle_ = requested;
    frame_servo_waypoint_ = false;
    if (legacy_servo_sweep_ && requested == axis.wire_angle && minimum < maximum) {
      // An equal command emits no pulses. Back off within the limits, then approach the target.
      const int below = requested - minimum;
      const int above = maximum - requested;
      frame_servo_angle_ = below >= above ? requested - std::min(4, below) :
        requested + std::min(4, above);
      frame_servo_waypoint_ = true;
    } else if (legacy_servo_sweep_ && requested != axis.wire_angle) {
      // The blocking Mega loop stops one degree before the command angle.
      const int endpoint = requested + (requested > axis.wire_angle ? 1 : -1);
      frame_servo_angle_ = std::clamp(endpoint, static_cast<int>(minimum), static_cast<int>(maximum));
    }
    const auto name = frame == Frame::yaw ? "cam_yaw" : "cam_pitch";
    set_frame("servo:" + std::string(name) + ":" + std::to_string(frame_servo_angle_), frame);
  }

  void finish_servo_frame(ServoAxis & axis, Time now)
  {
    if (legacy_servo_sweep_) {
      const int travel = std::abs(axis.wire_angle - frame_servo_angle_);
      next_servo_ = now + 15ms * travel + 30ms;
    }
    axis.wire_angle = frame_servo_angle_;
    if (frame_servo_waypoint_) {
      axis.requested.reset();
    } else {
      axis.requested = frame_servo_request_;
    }
  }

  void schedule(Time now)
  {
    if (!output_.empty()) {
      return;
    }
    if (pending_stop_) {
      pending_stop_ = false;
      set_frame("motor:stop", Frame::stop);
    } else if (hold_ != 0 && now >= next_drive_) {
      if (sent_pwm_ != status_.requested_pwm) {
        frame_pwm_ = status_.requested_pwm;
        set_frame("motor:speed:" + std::to_string(frame_pwm_), Frame::drive_speed);
      } else {
        set_frame("motor:" + std::string(directions[status_.requested_direction]), Frame::drive_direction);
      }
    } else if (query_ == Query::none && now >= next_battery_) {
      set_frame("read:battery", Frame::battery);
    } else if (query_ == Query::none && now >= next_dht_) {
      set_frame("read:dht", Frame::dht);
    } else if (camera_pwm_ && status_.link == Status::READY && status_.aim_requested &&
      query_ != Query::dht && camera_target_due(now))
    {
      frame_camera_target_ = {status_.requested_yaw, status_.requested_pitch};
      set_frame(camera_command(frame_camera_target_), Frame::camera);
    } else if (refresh_camera_ && status_.link == Status::READY && query_ != Query::dht) {
      refresh_camera_ = false;
      set_frame("servo:camera:refresh", Frame::regular);
    } else if (!camera_pwm_ && status_.link == Status::READY && status_.aim_requested &&
      now >= next_servo_ &&
      yaw_.requested != status_.requested_yaw)
    {
      set_servo_frame(Frame::yaw, yaw_, status_.requested_yaw, status_.yaw_min, status_.yaw_max);
    } else if (!camera_pwm_ && status_.link == Status::READY && status_.aim_requested &&
      now >= next_servo_ &&
      pitch_.requested != status_.requested_pitch)
    {
      set_servo_frame(
        Frame::pitch, pitch_, status_.requested_pitch, status_.pitch_min, status_.pitch_max);
    } else if (!target_frames_.empty() && status_.link == Status::READY) {
      set_frame(std::move(target_frames_.front()), Frame::regular);
      target_frames_.pop_front();
    }
  }

  bool camera_target_due(Time now) const
  {
    const CameraTarget target{status_.requested_yaw, status_.requested_pitch};
    if (pending_camera_) {
      return *pending_camera_ != target || now >= next_servo_;
    }
    return yaw_.requested != target[0] || pitch_.requested != target[1];
  }

  void write_frame(Time now)
  {
    if (output_.empty()) {
      return;
    }
    const auto count = ::write(fd_, output_.data() + output_offset_, output_.size() - output_offset_);
    if (count < 0) {
      if (errno != EAGAIN && errno != EINTR) {
        disconnect(now);
      }
      return;
    }
    output_offset_ += static_cast<std::size_t>(count);
    if (output_offset_ != output_.size()) {
      return;
    }
    output_.clear();
    output_offset_ = 0;
    switch (frame_) {
      case Frame::battery:
        query_ = Query::battery;
        query_deadline_ = now + reply_timeout;
        next_battery_ = now + poll_period;
        break;
      case Frame::dht:
        query_ = Query::dht;
        query_deadline_ = now + reply_timeout;
        next_dht_ = now + poll_period;
        break;
      case Frame::drive_speed:
        sent_pwm_ = frame_pwm_;
        break;
      case Frame::drive_direction:
        next_drive_ = now + renewal;
        break;
      case Frame::yaw:
        finish_servo_frame(yaw_, now);
        break;
      case Frame::pitch:
        finish_servo_frame(pitch_, now);
        break;
      case Frame::camera:
        pending_camera_ = frame_camera_target_;
        next_servo_ = now + camera_retry;
        break;
      default:
        break;
    }
  }

  void tick()
  {
    const auto now = Clock::now();
    if (fd_ < 0 && now >= next_open_) {
      open_port(now);
    }
    if (fd_ < 0) {
      return;
    }
    pollfd check{fd_, POLLIN, 0};
    if (poll(&check, 1, 0) > 0 && (check.revents & (POLLERR | POLLHUP | POLLNVAL))) {
      disconnect(now);
      return;
    }
    if (query_ != Query::none && now >= query_deadline_) {
      (query_ == Query::battery ? battery_ : dht_).failed = true;
      query_ = Query::none;
    }
    if (check.revents & POLLIN) {
      read_lines(now);
      if (fd_ < 0) {
        return;
      }
    }
    if (status_.link == Status::READY && now - last_good_reply_ >= stale_after) {
      status_.link = Status::STALE;
      stop_drive();
      change_generation();
      target_frames_.clear();
      status_.aim_requested = false;
      status_.lights_requested = false;
      pending_camera_.reset();
      refresh_camera_ = false;
      if (camera_pwm_) {
        yaw_.requested.reset();
        pitch_.requested.reset();
      }
    }
    if (hold_ != 0 && ns(now) >= lease_expires_ns_) {
      stop_drive();
    }
    if (startup_stop_at_ != Time{} && now >= startup_stop_at_) {
      pending_stop_ = true;
      startup_stop_at_ = Time{};
    }
    schedule(now);
    write_frame(now);
  }

  void publish_status()
  {
    const auto now = Clock::now();
    status_.battery_state = battery_.state(now);
    status_.dht_state = dht_.state(now);
    status_.battery_observed_ns = ns(battery_.observed);
    status_.dht_observed_ns = ns(dht_.observed);
    status_pub_->publish(status_);
  }

  std::string device_;
  std::chrono::milliseconds settle_{};
  int fd_ = -1;
  Time next_open_{};
  Time startup_stop_at_{};
  Time next_battery_{};
  Time next_dht_{};
  Time query_deadline_{};
  Time last_good_reply_{};
  Time next_drive_{};
  Time next_servo_{};
  Query query_ = Query::none;
  Sample battery_;
  Sample dht_;
  ServoAxis yaw_;
  ServoAxis pitch_;
  Status status_;
  std::mt19937_64 random_{std::random_device{}()};
  uint64_t hold_ = 0;
  uint64_t retired_hold_ = 0;
  int64_t lease_expires_ns_ = 0;
  uint8_t sent_pwm_ = 0;
  uint8_t frame_pwm_ = 0;
  uint16_t frame_servo_request_ = 90;
  uint16_t frame_servo_angle_ = 90;
  bool frame_servo_waypoint_ = false;
  bool legacy_servo_sweep_ = false;
  bool camera_pwm_ = false;
  bool refresh_camera_ = false;
  CameraTarget frame_camera_target_{};
  std::optional<CameraTarget> pending_camera_;
  bool pending_stop_ = false;
  bool discard_line_ = false;
  Frame frame_ = Frame::regular;
  std::size_t output_offset_ = 0;
  std::string input_;
  std::string output_;
  std::deque<std::string> target_frames_;
  rclcpp::Publisher<Status>::SharedPtr status_pub_;
  rclcpp::Subscription<Drive>::SharedPtr drive_sub_;
  rclcpp::Service<Aim>::SharedPtr aim_srv_;
  rclcpp::Service<Lights>::SharedPtr lights_srv_;
  rclcpp::TimerBase::SharedPtr io_timer_;
  rclcpp::TimerBase::SharedPtr status_timer_;
};
}

int main(int argc, char ** argv)
{
  rclcpp::init(argc, argv);
  rclcpp::spin(std::make_shared<Driver>());
  rclcpp::shutdown();
}
