#include "mapping.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <utility>

#include <geometry_msgs/msg/pose_stamped.hpp>
#include <nav_msgs/msg/occupancy_grid.hpp>
#include <nlohmann/json.hpp>
#include <rclcpp/rclcpp.hpp>
#include <sensor_msgs/msg/laser_scan.hpp>
#include <sensor_msgs/msg/point_cloud2.hpp>
#include <std_srvs/srv/trigger.hpp>
#include <zlib.h>

namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using Grid = nav_msgs::msg::OccupancyGrid;
using Pose = geometry_msgs::msg::PoseStamped;
using Cloud = sensor_msgs::msg::PointCloud2;
using Field = sensor_msgs::msg::PointField;
using Scan = sensor_msgs::msg::LaserScan;
using Reset = std_srvs::srv::Trigger;
using namespace std::chrono_literals;

constexpr size_t max_cells = 4 * 1024 * 1024;
constexpr size_t max_points = 4096;
constexpr auto freshness = 1s;

Json planar_pose(const geometry_msgs::msg::Pose & pose)
{
  const auto & q = pose.orientation;
  const auto yaw = std::atan2(2 * (q.w * q.z + q.x * q.y), 1 - 2 * (q.y * q.y + q.z * q.z));
  return {pose.position.x, pose.position.y, yaw};
}

bool same_grid(const Grid & a, const Grid & b)
{
  return a.info.width == b.info.width && a.info.height == b.info.height &&
         a.info.resolution == b.info.resolution && a.info.origin == b.info.origin &&
         a.data == b.data;
}

std::shared_ptr<const std::string> encode_grid(const Grid & grid)
{
  const auto & info = grid.info;
  const auto bytes = grid.data.size();
  if (grid.header.frame_id != "map" || bytes == 0 || bytes > max_cells ||
    bytes != static_cast<uint64_t>(info.width) * info.height ||
    info.width > 4096 || info.height > 4096 || !(info.resolution > 0))
  {
    return {};
  }
  // Each cell is an int8 in ROS row-major order. The newline terminates the
  // UTF-8 JSON header, followed by a zlib-wrapped DEFLATE payload.
  auto message = std::make_shared<std::string>(Json{
    {"width", info.width}, {"height", info.height}, {"resolution", info.resolution},
    {"origin", planar_pose(info.origin)}, {"encoding", "deflate-int8"}
  }.dump() + '\n');
  const auto offset = message->size();
  auto compressed = compressBound(bytes);
  message->resize(offset + compressed);
  if (compress2(reinterpret_cast<Bytef *>(message->data() + offset), &compressed,
    reinterpret_cast<const Bytef *>(grid.data.data()), bytes, Z_BEST_SPEED) != Z_OK)
  {
    return {};
  }
  message->resize(offset + compressed);
  return message;
}

std::optional<uint32_t> float_offset(const Cloud & cloud, const char * name)
{
  for (const auto & field : cloud.fields) {
    if (field.name == name && field.datatype == Field::FLOAT32 && field.count >= 1 &&
      cloud.point_step >= sizeof(float) && field.offset <= cloud.point_step - sizeof(float))
    {
      return field.offset;
    }
  }
  return std::nullopt;
}

Json map_points(const Cloud & cloud)
{
  auto points = Json::array();
  const auto x_offset = float_offset(cloud, "x");
  const auto y_offset = float_offset(cloud, "y");
  if (!x_offset || !y_offset || cloud.is_bigendian || cloud.height != 1 ||
    cloud.width > max_points || cloud.data.size() != static_cast<uint64_t>(cloud.width) * cloud.point_step)
  {
    return points;
  }
  for (size_t i = 0; i < cloud.width; ++i) {
    const auto * point = cloud.data.data() + i * cloud.point_step;
    float x, y;
    std::memcpy(&x, point + *x_offset, sizeof(x));
    std::memcpy(&y, point + *y_offset, sizeof(y));
    if (std::isfinite(x) && std::isfinite(y)) {
      points.push_back(std::round(static_cast<double>(x) * 1000) / 1000);
      points.push_back(std::round(static_cast<double>(y) * 1000) / 1000);
    }
  }
  return points;
}
}

struct Mapping::State
{
  State() : node(std::make_shared<rclcpp::Node>("gravis_mapping"))
  {
    reset_client = node->create_client<Reset>("/gravis/mapping/reset");
    scan_pub = node->create_publisher<Scan>("/gravis/mapping/scan", rclcpp::SensorDataQoS());
    grid_sub = node->create_subscription<Grid>(
      "/map", rclcpp::QoS(1).transient_local(), [this](Grid::ConstSharedPtr grid) {
        if (rclcpp::Time(grid->header.stamp).nanoseconds() < grid_after_ns ||
          (last_grid && same_grid(*last_grid, *grid)))
        {
          return;
        }
        if (auto message = encode_grid(*grid)) {
          std::lock_guard<std::mutex> lock(mutex);
          if (!reset_request) {
            last_grid = std::move(grid);
            map = std::move(message);
          }
        }
      });
    cloud_sub = node->create_subscription<Cloud>(
      "/scan_matched_points2", rclcpp::QoS(6), [this](Cloud::ConstSharedPtr cloud) {
        if (cloud->header.frame_id == "map" && cloud->width > 0 && cloud->width <= max_points) {
          const auto stamp = rclcpp::Time(cloud->header.stamp).nanoseconds();
          if (stamp > last_stamp && accepts(stamp)) {
            partial[stamp].cloud = std::move(cloud);
            partial[stamp].received = Clock::now();
            pair(stamp);
          }
        }
      });
    pose_sub = node->create_subscription<Pose>(
      "/tracked_pose", rclcpp::QoS(6), [this](Pose::ConstSharedPtr pose) {
        if (pose->header.frame_id == "map") {
          const auto stamp = rclcpp::Time(pose->header.stamp).nanoseconds();
          if (stamp > last_stamp && accepts(stamp)) {
            partial[stamp].pose = std::move(pose);
            pair(stamp);
          }
        }
      });
    timer = node->create_wall_timer(200ms, [this] { tick(); });
  }

  struct Partial
  {
    Cloud::ConstSharedPtr cloud;
    Pose::ConstSharedPtr pose;
    Clock::time_point received{};
  };

  bool accepts(int64_t stamp)
  {
    std::lock_guard<std::mutex> lock(mutex);
    return running && !reset_request && stamp >= accept_after_ns;
  }

  void forward_scan(const Scan & scan)
  {
    if (scan.header.frame_id != "laser_frame" || scan.ranges.empty()) {
      return;
    }
    std::lock_guard<std::mutex> lock(mutex);
    if (!running || reset_request || rclcpp::Time(scan.header.stamp).nanoseconds() < accept_after_ns) {
      return;
    }
    scan_pub->publish(scan);
    last_scan = Clock::now();
  }

  void tick()
  {
    bool enabled;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (reset_request && Clock::now() >= reset_deadline) {
        reset_client->remove_pending_request(*reset_request);
        reset_request.reset();
        reset_failed = true;
      }
      enabled = running;
    }
    if (!enabled) {
      // This also lets the Pi driver enter standby when /scan has no readers.
      scan_sub.reset();
      partial.clear();
      latest = {};
      return;
    }
    if (!scan_sub) {
      scan_sub = node->create_subscription<Scan>(
        "/scan", rclcpp::SensorDataQoS().keep_last(1),
        [this](const Scan & scan) { forward_scan(scan); });
    }
    publish_latest();
  }

  void complete_reset(bool success)
  {
    std::lock_guard<std::mutex> lock(mutex);
    reset_request.reset();
    reset_failed = !success;
    if (!success) {
      return;
    }
    ++generation;
    // Both old publishers have exited. Reject any samples still queued from them.
    grid_after_ns = accept_after_ns = node->now().nanoseconds();
    last_grid.reset();
    map.reset();
    live.reset();
    partial.clear();
    latest = {};
    last_stamp = 0;
    last_scan = {};
    last_match = {};
  }

  void pair(int64_t stamp)
  {
    const auto entry = partial.find(stamp);
    if (entry->second.cloud && entry->second.pose) {
      last_stamp = stamp;
      latest = std::move(entry->second);
      partial.erase(partial.begin(), std::next(entry));
    }
    while (partial.size() > 6) {
      partial.erase(partial.begin());
    }
  }

  void publish_latest()
  {
    if (!latest.cloud) {
      return;
    }
    auto matched = std::exchange(latest, {});
    if (Clock::now() - matched.received >= freshness) {
      return;
    }
    auto points = map_points(*matched.cloud);
    if (points.empty()) {
      return;
    }
    auto message = std::make_shared<const std::string>(Json{
      {"type", "live"}, {"stamp", std::to_string(last_stamp)},
      {"receivedMs", std::chrono::duration_cast<std::chrono::milliseconds>(
          matched.received.time_since_epoch()).count()},
      {"pose", planar_pose(matched.pose->pose)}, {"points", std::move(points)}
    }.dump());
    std::lock_guard<std::mutex> lock(mutex);
    if (running && !reset_request && last_stamp >= accept_after_ns) {
      live = std::move(message);
      last_match = matched.received;
    }
  }

  const std::string startup_id = std::to_string(
    std::chrono::system_clock::now().time_since_epoch().count());
  std::shared_ptr<rclcpp::Node> node;
  std::map<int64_t, Partial> partial;
  Partial latest;
  int64_t last_stamp = 0;
  Grid::ConstSharedPtr last_grid;
  int64_t grid_after_ns = 0;
  std::mutex mutex;
  std::shared_ptr<const std::string> map;
  std::shared_ptr<const std::string> live;
  bool running = true;
  bool reset_failed = false;
  uint64_t generation = 0;
  std::optional<int64_t> reset_request;
  Clock::time_point reset_deadline{};
  int64_t accept_after_ns = 0;
  Clock::time_point last_scan{};
  Clock::time_point last_match{};
  rclcpp::Subscription<Grid>::SharedPtr grid_sub;
  rclcpp::Publisher<Scan>::SharedPtr scan_pub;
  rclcpp::Subscription<Scan>::SharedPtr scan_sub;
  rclcpp::Subscription<Cloud>::SharedPtr cloud_sub;
  rclcpp::Subscription<Pose>::SharedPtr pose_sub;
  rclcpp::Client<Reset>::SharedPtr reset_client;
  rclcpp::TimerBase::SharedPtr timer;
};

Mapping::Mapping() : state_(std::make_unique<State>()) {}
Mapping::~Mapping() = default;

std::shared_ptr<rclcpp::Node> Mapping::node() const { return state_->node; }

void Mapping::set_running(bool running)
{
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->running != running) {
    state_->running = running;
    state_->accept_after_ns = state_->node->now().nanoseconds();
    state_->last_scan = {};
    state_->last_match = {};
    state_->live.reset();
  }
}

bool Mapping::running() const
{
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->running;
}

bool Mapping::can_reset() const
{
  std::lock_guard<std::mutex> lock(state_->mutex);
  return !state_->reset_request && state_->reset_client->service_is_ready();
}

void Mapping::reset()
{
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->reset_request || !state_->reset_client->service_is_ready()) {
    return;
  }
  try {
    const auto request = state_->reset_client->async_send_request(
      std::make_shared<Reset::Request>(), [this](rclcpp::Client<Reset>::SharedFuture response) {
        state_->complete_reset(response.get()->success);
      });
    state_->reset_request = request.request_id;
    state_->reset_deadline = Clock::now() + 10s;
    state_->reset_failed = false;
  } catch (const rclcpp::exceptions::RCLError & error) {
    state_->reset_failed = true;
    RCLCPP_WARN(state_->node->get_logger(), "Could not request map reset: %s", error.what());
  }
}

Mapping::Snapshot Mapping::snapshot() const
{
  std::lock_guard<std::mutex> lock(state_->mutex);
  const auto now = Clock::now();
  Status status;
  if (state_->reset_request) {
    status = Status::Resetting;
  } else if (state_->reset_failed) {
    status = Status::ResetFailed;
  } else if (!state_->running) {
    status = Status::Paused;
  } else if (state_->last_scan == Clock::time_point{}) {
    status = Status::WaitingForLidar;
  } else if (now - state_->last_scan >= freshness) {
    status = Status::LidarStale;
  } else if (!state_->live) {
    status = Status::WaitingForMatch;
  } else if (now - state_->last_match >= freshness) {
    status = Status::TrackingStale;
  } else {
    status = Status::Live;
  }
  return {state_->map, status == Status::Live ? state_->live : nullptr, status,
    state_->startup_id + "-" + std::to_string(state_->generation)};
}
