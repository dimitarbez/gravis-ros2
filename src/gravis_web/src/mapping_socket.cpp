#include "mapping_socket.hpp"

#include <chrono>
#include <memory>
#include <optional>
#include <utility>

#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/websocket.hpp>
#include <nlohmann/json.hpp>

#include "mapping.hpp"

namespace {
namespace net = boost::asio;
namespace beast = boost::beast;
namespace ws = beast::websocket;
using Error = boost::system::error_code;
using Clock = std::chrono::steady_clock;
using Status = Mapping::Status;
using Json = nlohmann::json;
using namespace std::chrono_literals;

const char * status_name(Status status)
{
  switch (status) {
    case Status::Resetting: return "resetting";
    case Status::ResetFailed: return "reset_failed";
    case Status::Paused: return "paused";
    case Status::WaitingForLidar: return "waiting_lidar";
    case Status::LidarStale: return "lidar_stale";
    case Status::WaitingForMatch: return "waiting_match";
    case Status::TrackingStale: return "tracking_stale";
    case Status::Live: return "live";
  }
  return "waiting_lidar";
}

class MappingSocket final : public std::enable_shared_from_this<MappingSocket>
{
public:
  MappingSocket(beast::tcp_stream stream, const Mapping & mapping)
  : socket_(std::move(stream)), timer_(socket_.get_executor()), mapping_(mapping) {}

  void run(const beast::http::request<beast::http::string_body> & request)
  {
    auto & stream = beast::get_lowest_layer(socket_);
    stream.expires_never();
    Error ignored;
    stream.socket().set_option(net::socket_base::send_buffer_size(16 * 1024), ignored);
    socket_.set_option(ws::stream_base::timeout::suggested(beast::role_type::server));
    socket_.read_message_max(64);
    socket_.async_accept(request, [self = shared_from_this()](Error error) {
      if (!error) {
        // Keep reading WebSocket control frames. Application data is rejected.
        self->socket_.async_read(self->input_, [self](Error, size_t) { self->finish(); });
        self->update();
      }
    });
  }

private:
  void update()
  {
    if (writing_) {
      if (Clock::now() - write_started_ >= 1s) {
        finish();
        return;
      }
    } else {
      auto latest = mapping_.snapshot();
      if (session_ != latest.session) {
        session_ = std::move(latest.session);
        status_.reset();
        map_.reset();
        live_.reset();
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
          Clock::now().time_since_epoch()).count();
        send_json({{"type", "session"}, {"id", session_}, {"clockMs", now_ms}});
      } else if (status_ != latest.status) {
        status_ = latest.status;
        if (!latest.live) {
          live_.reset();
        }
        send_json({{"type", "status"}, {"state", status_name(latest.status)}});
      } else if (latest.map && map_.lock() != latest.map) {
        map_ = latest.map;
        send(latest.map, false);
      } else if (latest.live && live_.lock() != latest.live && Clock::now() >= next_live_) {
        live_ = latest.live;
        next_live_ = Clock::now() + 200ms;
        send(latest.live, true);
      }
    }
    timer_.expires_after(50ms);
    timer_.async_wait([self = shared_from_this()](Error error) {
      if (!error) {
        self->update();
      }
    });
  }

  void send_json(const Json & message)
  {
    send(std::make_shared<const std::string>(message.dump()), true);
  }

  void send(std::shared_ptr<const std::string> payload, bool text)
  {
    writing_ = true;
    write_started_ = Clock::now();
    socket_.text(text);
    const auto buffer = net::buffer(*payload);
    socket_.async_write(buffer,
      [self = shared_from_this(), payload = std::move(payload)](Error error, size_t) {
        self->writing_ = false;
        if (error) {
          self->finish();
        }
      });
  }

  void finish()
  {
    timer_.cancel();
    Error ignored;
    beast::get_lowest_layer(socket_).socket().close(ignored);
  }

  ws::stream<beast::tcp_stream> socket_;
  net::steady_timer timer_;
  const Mapping & mapping_;
  std::string session_;
  beast::flat_buffer input_;
  std::weak_ptr<const std::string> map_;
  std::weak_ptr<const std::string> live_;
  std::optional<Status> status_;
  Clock::time_point write_started_{};
  Clock::time_point next_live_{};
  bool writing_ = false;
};
}

void accept_mapping(
  boost::beast::tcp_stream stream,
  const beast::http::request<beast::http::string_body> & request,
  const Mapping & mapping)
{
  std::make_shared<MappingSocket>(std::move(stream), mapping)->run(request);
}
