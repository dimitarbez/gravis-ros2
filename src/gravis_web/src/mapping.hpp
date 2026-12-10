#ifndef GRAVIS_WEB_MAPPING_HPP
#define GRAVIS_WEB_MAPPING_HPP

#include <memory>
#include <string>

namespace rclcpp {
class Node;
}

class Mapping final
{
public:
  enum class Status {
    Resetting, ResetFailed, Paused, WaitingForLidar, LidarStale, WaitingForMatch, TrackingStale, Live
  };

  struct Snapshot
  {
    // An immutable latest grid and live frame, shared across sockets.
    std::shared_ptr<const std::string> map;
    std::shared_ptr<const std::string> live;
    Status status;
    std::string session;
  };

  Mapping();
  ~Mapping();
  std::shared_ptr<rclcpp::Node> node() const;
  void set_running(bool running);
  bool running() const;
  bool can_reset() const;
  void reset();
  Snapshot snapshot() const;

private:
  struct State;
  std::unique_ptr<State> state_;
};

#endif
