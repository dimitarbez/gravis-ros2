#include "telemetry_history.hpp"

#include <algorithm>
#include <charconv>
#include <random>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace {
using namespace std::chrono_literals;
using Status = gravis_interfaces::msg::RobotStatus;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;

constexpr auto retention = 60min;
constexpr auto gap_after = 4500ms;
constexpr std::size_t event_limit = 5000;

int64_t ms(Time time)
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count();
}
}

TelemetryHistory::TelemetryHistory()
: started_(Clock::now()),
  cursor_prefix_(std::to_string(ms(started_)) + "-" + std::to_string(std::random_device{}()) + "-")
{}

void TelemetryHistory::observe(const Status & status, Time now)
{
  std::lock_guard<std::mutex> guard(mutex_);
  close_offline(now);
  const bool connected = status.link != Status::DISCONNECTED;
  // A stale battery changes the control generation even while DHT replies continue.
  if (!connected || (status.generation != generation_ && status.link != Status::STALE)) {
    gap(battery, now);
    gap(dht, now);
  }
  generation_ = status.generation;
  last_status_ = now;
  sample(battery, connected && status.battery_state == Status::FRESH,
    status.battery_observed_ns, status.battery_voltage, 0.0f, now);
  sample(dht, connected && status.dht_state == Status::FRESH,
    status.dht_observed_ns, status.temperature, status.humidity, now);
  prune(now);
}

void TelemetryHistory::sample(
  Sensor sensor, bool fresh, int64_t observed_ns, float value, float humidity, Time now)
{
  const Time observed(std::chrono::duration_cast<Time::duration>(std::chrono::nanoseconds(observed_ns)));
  auto & channel = channels_[sensor];
  if (!fresh || observed < started_ || observed > now || now - observed > gap_after) {
    gap(sensor, now);
    return;
  }
  if (observed <= channel.observed) {
    return;
  }
  if (observed - channel.observed > gap_after) {
    gap(sensor, observed);
  }
  events_.push_back({++sequence_, observed, sensor, value, humidity});
  channel = {observed, true};
}

void TelemetryHistory::gap(Sensor sensor, Time at)
{
  auto & channel = channels_[sensor];
  if (channel.open) {
    events_.push_back({++sequence_, std::min(at, channel.observed + gap_after), sensor, std::nullopt, 0.0f});
    channel.open = false;
  }
}

void TelemetryHistory::close_offline(Time now)
{
  if (last_status_ != Time{} && now - last_status_ >= controller_timeout) {
    gap(battery, last_status_ + controller_timeout);
    gap(dht, last_status_ + controller_timeout);
  }
}

void TelemetryHistory::maintain(Time now)
{
  std::lock_guard<std::mutex> guard(mutex_);
  close_offline(now);
  for (const auto sensor : {battery, dht}) {
    if (now - channels_[sensor].observed > gap_after) {
      gap(sensor, now);
    }
  }
  prune(now);
}

void TelemetryHistory::prune(Time now)
{
  // The two sensors publish independently, so observation times can be out of insertion order.
  const auto oldest = now - retention;
  const auto expired = std::remove_if(events_.begin(), events_.end(), [this, oldest](const Event & event) {
    if (event.at >= oldest) {
      return false;
    }
    discarded_through_ = std::max(discarded_through_, event.sequence);
    return true;
  });
  events_.erase(expired, events_.end());
  while (events_.size() > event_limit) {
    discarded_through_ = std::max(discarded_through_, events_.front().sequence);
    events_.pop_front();
  }
}

Json TelemetryHistory::snapshot(std::string_view after)
{
  uint64_t position = 0;
  bool valid = after.substr(0, cursor_prefix_.size()) == cursor_prefix_;
  if (valid) {
    after.remove_prefix(cursor_prefix_.size());
    const auto end = after.data() + after.size();
    const auto result = std::from_chars(after.data(), end, position);
    valid = result.ec == std::errc{} && result.ptr == end;
  }

  bool replace;
  uint64_t sequence;
  Time now;
  std::vector<Event> snapshot_events;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    now = Clock::now();
    prune(now);
    replace = !valid || position < discarded_through_ || position > sequence_;
    sequence = sequence_;
    const auto newer = std::upper_bound(events_.begin(), events_.end(), position,
      [](uint64_t cursor, const Event & event) {return cursor < event.sequence;});
    snapshot_events.assign(replace ? events_.begin() : newer, events_.end());
  }

  Json voltage = Json::array();
  Json environment = Json::array();
  for (const auto & event : snapshot_events) {
    Json point = Json::array({ms(event.at), event.value ? Json(*event.value) : Json(nullptr)});
    if (event.sensor == battery) {
      voltage.push_back(std::move(point));
    } else {
      point.push_back(event.value ? Json(event.humidity) : Json(nullptr));
      environment.push_back(std::move(point));
    }
  }
  return {{"nowMs", ms(now)}, {"cursor", cursor_prefix_ + std::to_string(sequence)},
    {"replace", replace}, {"battery", std::move(voltage)}, {"dht", std::move(environment)}};
}
