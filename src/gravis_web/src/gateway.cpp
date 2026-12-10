#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include <ament_index_cpp/get_package_share_directory.hpp>
#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <nlohmann/json.hpp>
#include <rclcpp/rclcpp.hpp>
#include <sensor_msgs/msg/image.hpp>
#include <gravis_interfaces/msg/drive_command.hpp>
#include <gravis_interfaces/msg/robot_status.hpp>
#include <gravis_interfaces/srv/set_camera_aim.hpp>
#include <gravis_interfaces/srv/set_lights.hpp>

#include "speaker.hpp"
#include "mapping.hpp"
#include "mapping_socket.hpp"
#include "music.hpp"
#include "music_http.hpp"
#include "talk.hpp"
#include "telemetry_history.hpp"

namespace {
namespace net = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ws = beast::websocket;
using tcp = net::ip::tcp;
using Error = boost::system::error_code;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
using Drive = gravis_interfaces::msg::DriveCommand;
using Status = gravis_interfaces::msg::RobotStatus;
using Aim = gravis_interfaces::srv::SetCameraAim;
using Lights = gravis_interfaces::srv::SetLights;
using namespace std::chrono_literals;

int64_t ns(Time time)
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count();
}

std::optional<int> field(const Json & input, const char * name, int minimum, int maximum)
{
  const auto it = input.find(name);
  if (it == input.end() || !it->is_number_integer()) {
    return std::nullopt;
  }
  const auto value = it->get<int64_t>();
  return value >= minimum && value <= maximum ? std::optional<int>(value) : std::nullopt;
}

bool preset(int pwm)
{
  return pwm == 50 || pwm == 100 || pwm == 150 || pwm == 200 || pwm == 255;
}

struct Controller
{
  Status status;
  bool online;
};

class Gateway final : public rclcpp::Node
{
public:
  Gateway() : Node("gravis_web")
  {
    address = declare_parameter<std::string>("http_address", "0.0.0.0");
    port = declare_parameter<int>("http_port", 8080);
    video_port = declare_parameter<int>("video_port", 8081);
    talk_enabled = declare_parameter<bool>("talk_enabled", false);
    talk_pcm = declare_parameter<std::string>("talk_pcm", "plughw:CARD=Headphones,DEV=0");
    music_directory = declare_parameter<std::string>("music_directory", "/var/lib/gravis/music");
    public_origin = declare_parameter<std::string>("public_origin", "");
    if (declare_parameter<bool>("mapping_enabled", false)) {
      mapping = std::make_shared<Mapping>();
    }
    if (port < 1 || port > 65535 || video_port < 1 || video_port > 65535 || port == video_port) {
      throw std::invalid_argument("HTTP and video ports must be distinct valid TCP ports");
    }
    drive_pub_ = create_publisher<Drive>("/gravis/drive", rclcpp::QoS(16));
    status_sub_ = create_subscription<Status>(
      "/gravis/status", rclcpp::QoS(1).transient_local(),
      [this](const Status & status) {
        const auto now = Clock::now();
        {
          std::lock_guard<std::mutex> guard(mutex_);
          status_ = status;
          last_status_ = now;
        }
        history_.observe(status, now);
      });
    history_timer_ = create_wall_timer(100ms, [this] { history_.maintain(Clock::now()); });
    frame_sub_ = create_subscription<sensor_msgs::msg::Image>(
      "/camera/image_raw", rclcpp::SensorDataQoS(),
      [this](sensor_msgs::msg::Image::ConstSharedPtr) { frame_ns_ = ns(Clock::now()); });
    aim_ = create_client<Aim>("/gravis/set_camera_aim");
    lights_ = create_client<Lights>("/gravis/set_lights");
    prune_ = create_wall_timer(2s, [this] {
      const auto oldest = std::chrono::system_clock::now() - 2s;
      aim_->prune_requests_older_than(oldest);
      lights_->prune_requests_older_than(oldest);
    });
  }

  Controller controller()
  {
    std::lock_guard<std::mutex> guard(mutex_);
    return {status_, last_status_ != Time{} && Clock::now() - last_status_ < controller_timeout};
  }

  Json telemetry_history(std::string_view after) { return history_.snapshot(after); }

  std::string video_state() const
  {
    const auto frame = frame_ns_.load();
    if (frame == 0) {
      return "Waiting for video";
    }
    return ns(Clock::now()) - frame < 2'000'000'000 ? "Live" : "Video stale";
  }

  void publish(const Drive & command) { drive_pub_->publish(command); }

  void aim(int yaw, int pitch)
  {
    if (aim_->service_is_ready()) {
      auto request = std::make_shared<Aim::Request>();
      request->yaw = yaw;
      request->pitch = pitch;
      aim_->async_send_request(request);
    }
  }

  void lights(int action, const Json & input, const Status & status)
  {
    if (!lights_->service_is_ready()) {
      return;
    }
    auto request = std::make_shared<Lights::Request>();
    request->action = action;
    if (action == Lights::Request::SET_FRONT || action == Lights::Request::SET_REAR) {
      const auto red = field(input, "r", 0, 255);
      const auto green = field(input, "g", 0, 255);
      const auto blue = field(input, "b", 0, 255);
      if (!red || !green || !blue) {
        return;
      }
      request->rgb = {static_cast<uint8_t>(*red), static_cast<uint8_t>(*green), static_cast<uint8_t>(*blue)};
    }
    if (action == Lights::Request::START_ANIMATION) {
      const auto animation = input.find("animation");
      if (animation == input.end() || !animation->is_string()) {
        return;
      }
      const auto name = animation->get<std::string>();
      if (std::find(status.supported_animations.begin(), status.supported_animations.end(), name) ==
        status.supported_animations.end())
      {
        return;
      }
      request->animation = name;
    }
    lights_->async_send_request(request);
  }

  std::string address;
  int port;
  int video_port;
  bool talk_enabled;
  std::string talk_pcm;
  std::string music_directory;
  std::string public_origin;
  std::shared_ptr<Mapping> mapping;

private:
  std::mutex mutex_;
  Status status_;
  Time last_status_{};
  TelemetryHistory history_;
  std::atomic<int64_t> frame_ns_{0};
  rclcpp::Publisher<Drive>::SharedPtr drive_pub_;
  rclcpp::Subscription<Status>::SharedPtr status_sub_;
  rclcpp::Subscription<sensor_msgs::msg::Image>::SharedPtr frame_sub_;
  rclcpp::Client<Aim>::SharedPtr aim_;
  rclcpp::Client<Lights>::SharedPtr lights_;
  rclcpp::TimerBase::SharedPtr history_timer_;
  rclcpp::TimerBase::SharedPtr prune_;
};

class Control
{
public:
  Control(Gateway & gateway, Speaker * speaker, MusicLibrary & music)
  : gateway_(gateway), speaker_(speaker), music_(music) {}

  Json snapshot(uint64_t session)
  {
    const auto controller = gateway_.controller();
    const auto & state = controller.status;
    check_owner(controller);
    const auto link = controller.online ? state.link : Status::DISCONNECTED;
    const std::array<const char *, 4> labels{
      "Controller offline", "Connecting controller", "Controller online", "Controller stale"};
    Json audio = {{"enabled", speaker_ != nullptr}, {"revision", music_.revision()}};
    if (speaker_) {
      const auto sound = speaker_->snapshot(session);
      audio.update({
        {"mic", sound.mic}, {"horn", sound.horn}, {"ownsHorn", sound.owns_horn},
        {"hornBusy", sound.horn_busy}, {"track", sound.track_id},
        {"trackName", sound.track_name}, {"state", sound.music_state}, {"error", sound.error},
        {"playback", sound.playback}, {"position", sound.position}, {"duration", sound.duration}
      });
    }
    return {
      {"audio", std::move(audio)}, {"controller", labels.at(link)}, {"ready", link == Status::READY},
      {"video", gateway_.video_state()}, {"talkEnabled", gateway_.talk_enabled},
      {"mappingEnabled", static_cast<bool>(gateway_.mapping)},
      {"mappingRunning", gateway_.mapping && gateway_.mapping->running()},
      {"mappingResetAvailable", gateway_.mapping && gateway_.mapping->can_reset()},
      {"generation", std::to_string(state.generation)},
      {"driveEnabled", state.drive_enabled && link == Status::READY && !state.battery_low},
      {"ownsDrive", owner_ == session}, {"driveBusy", owner_ != 0 && owner_ != session},
      {"batteryLow", state.battery_low}, {"direction", state.requested_direction},
      {"battery", state.battery_voltage}, {"batteryState", sample_state(state.battery_state, link)},
      {"temperature", state.temperature}, {"humidity", state.humidity},
      {"dhtState", sample_state(state.dht_state, link)},
      {"aimRequested", state.aim_requested}, {"yaw", state.requested_yaw}, {"pitch", state.requested_pitch},
      {"yawMin", state.yaw_min}, {"yawMax", state.yaw_max}, {"yawCenter", state.yaw_center},
      {"pitchMin", state.pitch_min}, {"pitchMax", state.pitch_max}, {"pitchCenter", state.pitch_center},
      {"yawLeftStep", state.yaw_left_step}, {"pitchUpStep", state.pitch_up_step},
      {"lightsRequested", state.lights_requested}, {"front", state.requested_front},
      {"rear", state.requested_rear}, {"animation", state.requested_animation},
      {"animations", state.supported_animations}
    };
  }

  void handle(uint64_t session, const Json & input, Time expires)
  {
    if (!input.is_object()) {
      return;
    }
    const auto type = input.find("type");
    if (type == input.end() || !type->is_string()) {
      return;
    }
    if (*type == "horn_press" || *type == "horn_renew" || *type == "horn_release") {
      if (speaker_) {
        if (*type == "horn_release") {
          speaker_->release_horn(session);
        } else {
          speaker_->horn(session, *type == "horn_press", expires);
        }
      }
      return;
    }
    if (*type == "mapping") {
      const auto running = input.find("running");
      if (gateway_.mapping && running != input.end() && running->is_boolean()) {
        gateway_.mapping->set_running(running->get<bool>());
      }
      return;
    }
    if (*type == "reset_map") {
      if (gateway_.mapping) {
        gateway_.mapping->reset();
      }
      return;
    }
    const auto controller = gateway_.controller();
    check_owner(controller);
    const auto & status = controller.status;
    if (*type == "stop") {
      const bool emergency = input.contains("global") && input["global"] == true;
      if (owner_ == session || emergency) {
        stop(status.generation);
      }
      return;
    }
    if (!controller.online || status.link != Status::READY) {
      return;
    }
    if (*type == "aim") {
      const auto yaw = field(input, "yaw", 0, 180);
      const auto pitch = field(input, "pitch", 0, 180);
      if (yaw && pitch) {
        gateway_.aim(*yaw, *pitch);
      }
    } else if (*type == "lights") {
      if (const auto action = field(input, "action", 1, 6)) {
        gateway_.lights(*action, input, status);
      }
    } else if (*type == "press" || *type == "renew") {
      const auto generation = input.find("generation");
      if (generation == input.end() || *generation != std::to_string(status.generation)) {
        return;
      }
      drive(session, *type == "press", input, expires, status);
    }
  }

  void disconnected(uint64_t session)
  {
    if (speaker_) {
      speaker_->release_horn(session);
    }
    if (owner_ == session) {
      stop(generation_);
    }
  }

private:
  static uint8_t sample_state(uint8_t state, uint8_t link)
  {
    return link != Status::READY && state == Status::FRESH ? Status::SAMPLE_STALE : state;
  }

  void check_owner(const Controller & controller)
  {
    if (owner_ != 0 && (!controller.online || controller.status.link != Status::READY ||
      controller.status.battery_low || controller.status.generation != generation_ ||
      Clock::now() >= expires_))
    {
      stop(generation_);
    }
  }

  void stop(uint64_t generation)
  {
    Drive command;
    command.action = Drive::STOP;
    command.hold_id = hold_;
    command.generation = generation;
    gateway_.publish(command);
    owner_ = 0;
    hold_ = 0;
  }

  void drive(uint64_t session, bool press, const Json & input, Time expires, const Status & status)
  {
    const auto now = Clock::now();
    const auto speed = field(input, "pwm", 50, 255);
    const auto direction = field(input, "direction", Drive::FORWARD, Drive::RIGHT);
    if (!status.drive_enabled || status.battery_low || expires <= now || !speed ||
      !preset(*speed) || !direction)
    {
      return;
    }
    if (press && owner_ == 0) {
      owner_ = session;
      hold_ = static_cast<uint64_t>(ns(now));
      generation_ = status.generation;
      direction_ = *direction;
    } else if (press || owner_ != session || *direction != direction_ || expires <= expires_) {
      return;
    }
    expires_ = expires;
    Drive command;
    command.action = press ? Drive::PRESS : Drive::RENEW;
    command.direction = direction_;
    command.pwm = *speed;
    command.generation = generation_;
    command.hold_id = hold_;
    command.expires_ns = ns(expires_);
    gateway_.publish(command);
  }

  Gateway & gateway_;
  Speaker * speaker_;
  MusicLibrary & music_;
  uint64_t owner_ = 0;
  uint64_t hold_ = 0;
  uint64_t generation_ = 0;
  int direction_ = 0;
  Time expires_{};
};

using Request = http::request<http::string_body>;

class Browser final : public std::enable_shared_from_this<Browser>
{
public:
  Browser(beast::tcp_stream stream, Control & control, uint64_t session)
  : socket_(std::move(stream)), clock_(socket_.get_executor()), control_(control), session_(session)
  {}

  void run(const Request & request)
  {
    beast::get_lowest_layer(socket_).expires_never();
    socket_.set_option(ws::stream_base::timeout::suggested(beast::role_type::server));
    socket_.read_message_max(1024);
    socket_.async_accept(request, [self = shared_from_this()](Error error) {
      if (!error) {
        self->read();
        self->update();
      }
    });
  }

private:
  void read()
  {
    socket_.async_read(buffer_, [self = shared_from_this()](Error error, std::size_t) {
      if (error) {
        self->finish();
        return;
      }
      if (self->socket_.got_text()) {
        const auto input = Json::parse(beast::buffers_to_string(self->buffer_.data()), nullptr, false);
        const auto ticket = field(input, "ticket", 1, INT32_MAX);
        Time expires{};
        if (ticket) {
          for (const auto & issued : self->tickets_) {
            if (issued.first == *ticket) {
              expires = issued.second;
            }
          }
        }
        self->control_.handle(self->session_, input, expires);
      }
      self->buffer_.consume(self->buffer_.size());
      self->read();
    });
  }

  void update()
  {
    if (!writing_) {
      const auto now = Clock::now();
      while (!tickets_.empty() && tickets_.front().second <= now) {
        tickets_.pop_front();
      }
      next_ticket_ = next_ticket_ == INT32_MAX ? 1 : next_ticket_ + 1;
      tickets_.emplace_back(next_ticket_, now + 300ms);
      auto snapshot = control_.snapshot(session_);
      snapshot["ticket"] = next_ticket_;
      output_ = snapshot.dump();
      writing_ = true;
      socket_.text(true);
      socket_.async_write(net::buffer(output_), [self = shared_from_this()](Error error, std::size_t) {
        self->writing_ = false;
        if (error) {
          self->finish();
        }
      });
    }
    clock_.expires_after(100ms);
    clock_.async_wait([self = shared_from_this()](Error error) {
      if (!error && !self->closed_) {
        self->update();
      }
    });
  }

  void finish()
  {
    if (!closed_) {
      closed_ = true;
      clock_.cancel();
      control_.disconnected(session_);
      Error ignored;
      beast::get_lowest_layer(socket_).socket().close(ignored);
    }
  }

  ws::stream<beast::tcp_stream> socket_;
  net::steady_timer clock_;
  Control & control_;
  uint64_t session_;
  int next_ticket_ = 0;
  bool writing_ = false;
  bool closed_ = false;
  std::deque<std::pair<int, Time>> tickets_;
  beast::flat_buffer buffer_;
  std::string output_;
};

class Video final : public std::enable_shared_from_this<Video>
{
public:
  Video(beast::tcp_stream stream, int port, bool as_bytes)
  : browser_(std::move(stream)), upstream_(browser_.get_executor()),
    endpoint_(net::ip::address_v4::loopback(), static_cast<uint16_t>(port)), as_bytes_(as_bytes)
  {
    request_.version(11);
    request_.method(http::verb::get);
    request_.target("/stream?topic=/camera/image_raw&type=mjpeg&quality=80&qos_profile=sensor_data");
    request_.set(http::field::host, "localhost");
    request_.set(http::field::connection, "close");
  }

  void run()
  {
    upstream_.expires_after(2s);
    upstream_.async_connect(endpoint_, [self = shared_from_this()](Error error) {
      if (error) {
        self->unavailable();
        return;
      }
      http::async_write(self->upstream_, self->request_,
        [self](Error write_error, std::size_t) {
          if (write_error) {
            self->unavailable();
          } else if (self->as_bytes_) {
            self->transfer_as_bytes();
          } else {
            self->transfer();
          }
        });
    });
  }

private:
  void unavailable()
  {
    failure_.version(11);
    failure_.result(http::status::service_unavailable);
    failure_.keep_alive(false);
    failure_.body() = "Video unavailable";
    failure_.prepare_payload();
    http::async_write(browser_, failure_, [self = shared_from_this()](Error, std::size_t) {});
  }

  void transfer_as_bytes()
  {
    // WebKit handles multipart/x-mixed-replace as an image and cancels Fetch.
    // The dashboard reads the same JPEG parts as bytes to detect a stalled stream.
    net::async_read_until(upstream_, net::dynamic_buffer(preface_, 16384), "\r\n\r\n",
      [self = shared_from_this()](Error error, std::size_t header_size) {
        if (error) {
          self->unavailable();
          return;
        }
        constexpr std::string_view multipart = "multipart/x-mixed-replace";
        const auto type = self->preface_.find(multipart);
        if (type < header_size) {
          const auto line_end = self->preface_.find("\r\n", type);
          self->preface_.replace(type, line_end - type, "application/octet-stream");
        }
        net::async_write(self->browser_, net::buffer(self->preface_),
          [self](Error write_error, std::size_t) {
            if (!write_error) {
              self->transfer();
            }
          });
      });
  }

  void transfer()
  {
    upstream_.expires_after(5s);
    upstream_.async_read_some(net::buffer(chunk_),
      [self = shared_from_this()](Error error, std::size_t count) {
        if (!error) {
          self->browser_.expires_after(5s);
          net::async_write(self->browser_, net::buffer(self->chunk_.data(), count),
            [self](Error write_error, std::size_t) {
              if (!write_error) {
                self->transfer();
              }
            });
        }
      });
  }

  beast::tcp_stream browser_;
  beast::tcp_stream upstream_;
  tcp::endpoint endpoint_;
  bool as_bytes_;
  std::string preface_;
  http::request<http::empty_body> request_;
  http::response<http::string_body> failure_;
  std::array<char, 16384> chunk_{};
};

struct Asset
{
  std::string type;
  std::string content;
};

using Assets = std::map<std::string, Asset>;

Assets load_assets()
{
  const std::string path = ament_index_cpp::get_package_share_directory("gravis_web") + "/public";
  const std::map<std::string, std::pair<std::string, std::string>> files{
    {"/", {"index.html", "text/html; charset=utf-8"}},
    {"/app.js", {"app.js", "text/javascript; charset=utf-8"}},
    {"/mapping.js", {"mapping.js", "text/javascript; charset=utf-8"}},
    {"/mic.js", {"mic.js", "text/javascript; charset=utf-8"}},
    {"/music.js", {"music.js", "text/javascript; charset=utf-8"}},
    {"/picture.js", {"picture.js", "text/javascript; charset=utf-8"}},
    {"/telemetry.js", {"telemetry.js", "text/javascript; charset=utf-8"}},
    {"/mic-worklet.js", {"mic-worklet.js", "text/javascript; charset=utf-8"}},
    {"/style.css", {"style.css", "text/css; charset=utf-8"}}
  };
  Assets assets;
  for (const auto & entry : files) {
    const auto & [filename, type] = entry.second;
    std::ifstream stream(path + "/" + filename);
    if (!stream) {
      throw std::runtime_error("Cannot load dashboard asset " + filename);
    }
    assets.emplace(entry.first, Asset{type, {std::istreambuf_iterator<char>(stream), {}}});
  }
  return assets;
}

class Http final : public std::enable_shared_from_this<Http>
{
public:
  Http(
    tcp::socket socket, Control & control, const Assets & assets, Gateway & gateway,
    std::shared_ptr<Speaker> speaker, std::shared_ptr<MusicLibrary> music, uint64_t session)
  : stream_(std::move(socket)), control_(control), assets_(assets), gateway_(gateway),
    speaker_(std::move(speaker)), music_(std::move(music)), session_(session)
  {}

  void run()
  {
    stream_.expires_after(5s);
    parser_.body_limit(std::numeric_limits<uint64_t>::max());
    http::async_read_header(stream_, buffer_, parser_,
      [self = shared_from_this()](Error error, std::size_t) {
        if (!error) {
          self->read_body();
        }
      });
  }

private:
  bool same_origin(const Request & request) const
  {
    const auto expected = gateway_.public_origin.empty() ?
      "http://" + std::string(request[http::field::host]) : gateway_.public_origin;
    return request[http::field::origin] == expected;
  }

  void read_body()
  {
    const auto & request = parser_.get();
    const bool upload = request.method() == http::verb::post && request.target() == "/music/tracks";
    const bool changes_music = request.method() != http::verb::get &&
      request.target().starts_with("/music/");
    if (changes_music && !same_origin(request)) {
      send_json(http::status::forbidden, {{"error", "Origin rejected"}}, request.version());
      return;
    }
    const auto limit = upload ? MusicLibrary::max_upload_bytes : 1024;
    if (parser_.content_length().value_or(0) > limit) {
      send_json(http::status::payload_too_large,
        {{"error", upload ? "Uploads must be 64 MiB or smaller" : "Request body is too large"}},
        request.version());
      return;
    }
    parser_.body_limit(limit);
    if (upload) {
      upload_music(std::move(stream_), std::move(buffer_), std::move(parser_), music_);
      return;
    }
    http::async_read(stream_, buffer_, parser_,
      [self = shared_from_this()](Error error, std::size_t) {
        if (!error) {
          self->route(self->parser_.get());
        }
      });
  }

  void route_music(const Request & request)
  {
    const auto target = request.target();
    const auto method = request.method();
    const auto version = request.version();
    try {
      if (target == "/music/tracks" && method == http::verb::get) {
        send_json(http::status::ok, music_->list(), version);
      } else if (target.starts_with("/music/tracks/") && method == http::verb::delete_) {
        music_->erase(std::string(target.substr(std::string_view("/music/tracks/").size())), speaker_.get());
        send_json(http::status::ok, {{"deleted", true}}, version);
      } else if (target == "/music/play" && method == http::verb::post) {
        if (!speaker_) {
          throw MusicError(http::status::service_unavailable, "Speaker unavailable");
        }
        const auto input = Json::parse(request.body(), nullptr, false);
        if (!input.is_object() || !input.contains("id") || !input["id"].is_string()) {
          throw MusicError(http::status::bad_request, "Choose a saved track");
        }
        if (speaker_->snapshot().mic || speaker_->start_music(music_->track(input["id"])) == Speaker::Result::busy) {
          throw MusicError(http::status::conflict, "Speaker in use by the live mic");
        }
        send_json(http::status::accepted, {{"accepted", true}}, version);
      } else if (target == "/music/seek" && method == http::verb::post) {
        if (!speaker_) {
          throw MusicError(http::status::service_unavailable, "Speaker unavailable");
        }
        const auto input = Json::parse(request.body(), nullptr, false);
        if (!input.is_object() || !input.contains("id") || !input["id"].is_string() ||
          !input.contains("position") || !input["position"].is_number())
        {
          throw MusicError(http::status::bad_request, "Choose a playback position");
        }
        const auto result = speaker_->seek_music(input["id"], input["position"].get<double>());
        if (result == Speaker::Result::track_changed) {
          throw MusicError(http::status::conflict, "The current track changed");
        }
        if (result == Speaker::Result::invalid_position) {
          throw MusicError(http::status::bad_request, "Choose a position within the track");
        }
        send_json(http::status::ok, {{"playback", speaker_->snapshot().playback}}, version);
      } else if (target == "/music/stop" && method == http::verb::post) {
        if (speaker_) {
          speaker_->stop_music();
        }
        send_json(http::status::ok, {{"stopped", true}}, version);
      } else {
        send_json(http::status::not_found, {{"error", "Not found"}}, version);
      }
    } catch (const MusicError & error) {
      send_json(error.status, {{"error", error.what()}}, version);
    }
  }

  void send_json(http::status status, const Json & body, int version)
  {
    send(status, "application/json", body.dump(), version);
  }

  void route(const Request & request)
  {
    constexpr std::string_view history_path = "/telemetry-history";
    constexpr std::string_view history_query = "/telemetry-history?after=";
    const std::string target(request.target());
    if (request.target().starts_with("/music/")) {
      route_music(request);
    } else if (request.method() != http::verb::get) {
      send(http::status::method_not_allowed, "text/plain", "Method not allowed", request.version());
    } else if ((target == "/control" || (target == "/talk" && speaker_) ||
      (target == "/mapping" && gateway_.mapping)) && ws::is_upgrade(request))
    {
      if (!same_origin(request)) {
        send(http::status::forbidden, "text/plain", "Origin rejected", request.version());
      } else if (target == "/talk") {
        accept_talk(std::move(stream_), request, speaker_, session_);
      } else if (target == "/mapping") {
        accept_mapping(std::move(stream_), request, *gateway_.mapping);
      } else {
        std::make_shared<Browser>(std::move(stream_), control_, session_)->run(request);
      }
    } else if (target == "/video.mjpg") {
      const bool as_bytes = request[http::field::accept] == "application/octet-stream";
      std::make_shared<Video>(std::move(stream_), gateway_.video_port, as_bytes)->run();
    } else if (target == history_path || target.find(history_query) == 0) {
      const auto after = target == history_path ? std::string_view{} :
        std::string_view(target).substr(history_query.size());
      send(http::status::ok, "application/json", gateway_.telemetry_history(after).dump(), request.version());
    } else if (const auto found = assets_.find(target); found != assets_.end()) {
      send(http::status::ok, found->second.type, found->second.content, request.version());
    } else {
      send(http::status::not_found, "text/plain", "Not found", request.version());
    }
  }

  void send(http::status status, const std::string & type, const std::string & body, int version)
  {
    response_.version(version);
    response_.result(status);
    response_.set(http::field::content_type, type);
    response_.set(http::field::cache_control, "no-store");
    response_.keep_alive(false);
    response_.body() = body;
    response_.prepare_payload();
    http::async_write(stream_, response_, [self = shared_from_this()](Error, std::size_t) {});
  }

  beast::tcp_stream stream_;
  Control & control_;
  const Assets & assets_;
  Gateway & gateway_;
  std::shared_ptr<Speaker> speaker_;
  std::shared_ptr<MusicLibrary> music_;
  uint64_t session_;
  beast::flat_buffer buffer_;
  http::request_parser<http::string_body> parser_;
  http::response<http::string_body> response_;
};

class Server
{
public:
  Server(net::io_context & io, Gateway & gateway)
  : speaker_(gateway.talk_enabled ? std::make_shared<Speaker>(gateway.talk_pcm, gateway.get_logger()) : nullptr),
    music_(std::make_shared<MusicLibrary>(gateway.music_directory)),
    control_(gateway, speaker_.get(), *music_), assets_(load_assets()), gateway_(gateway),
    acceptor_(io, {net::ip::make_address(gateway.address), static_cast<uint16_t>(gateway.port)})
  {
    accept();
  }

  void stop_uploads() {music_->shutdown();}

private:
  void accept()
  {
    acceptor_.async_accept([this](Error error, tcp::socket socket) {
      if (!error) {
        std::make_shared<Http>(std::move(socket), control_, assets_, gateway_, speaker_, music_, ++sessions_)->run();
      }
      if (acceptor_.is_open()) {
        accept();
      }
    });
  }

  std::shared_ptr<Speaker> speaker_;
  std::shared_ptr<MusicLibrary> music_;
  Control control_;
  Assets assets_;
  Gateway & gateway_;
  tcp::acceptor acceptor_;
  uint64_t sessions_ = 0;
};
}

int main(int argc, char ** argv)
{
  rclcpp::init(argc, argv);
  auto gateway = std::make_shared<Gateway>();
  net::io_context io;
  Server server(io, *gateway);
  std::thread network([&io] { io.run(); });
  // Grid compression and scan pairing run outside the control ROS executor.
  std::thread mapping_worker;
  if (gateway->mapping) {
    mapping_worker = std::thread([mapping = gateway->mapping] { rclcpp::spin(mapping->node()); });
  }
  rclcpp::spin(gateway);
  io.stop();
  network.join();
  server.stop_uploads();
  if (rclcpp::ok()) {
    rclcpp::shutdown();
  }
  if (mapping_worker.joinable()) {
    mapping_worker.join();
  }
}
