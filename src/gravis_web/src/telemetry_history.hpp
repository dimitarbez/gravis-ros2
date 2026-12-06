#ifndef GRAVIS_WEB__TELEMETRY_HISTORY_HPP_
#define GRAVIS_WEB__TELEMETRY_HISTORY_HPP_

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include <gravis_interfaces/msg/robot_status.hpp>
#include <nlohmann/json_fwd.hpp>

inline constexpr auto controller_timeout = std::chrono::milliseconds(750);

class TelemetryHistory
{
public:
  using Time = std::chrono::steady_clock::time_point;

  TelemetryHistory();
  void observe(const gravis_interfaces::msg::RobotStatus & status, Time now);
  void maintain(Time now);
  nlohmann::json snapshot(std::string_view after);

private:
  enum Sensor { battery, dht };

  struct Channel
  {
    Time observed{};
    bool open = false;
  };

  struct Event
  {
    uint64_t sequence;
    Time at;
    Sensor sensor;
    std::optional<float> value;
    float humidity;
  };

  void sample(Sensor sensor, bool fresh, int64_t observed_ns, float value, float humidity, Time now);
  void gap(Sensor sensor, Time at);
  void close_offline(Time now);
  void prune(Time now);

  std::mutex mutex_;
  const Time started_;
  const std::string cursor_prefix_;
  Time last_status_{};
  uint64_t generation_ = 0;
  uint64_t sequence_ = 0;
  uint64_t discarded_through_ = 0;
  std::array<Channel, 2> channels_;
  std::deque<Event> events_;
};

#endif  // GRAVIS_WEB__TELEMETRY_HISTORY_HPP_
