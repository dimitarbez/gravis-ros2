#include "music_http.hpp"

#include <algorithm>
#include <array>
#include <chrono>

#include <boost/asio/post.hpp>
#include <boost/beast/http.hpp>
#include <nlohmann/json.hpp>

#include "music.hpp"

namespace {
namespace net = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using Error = boost::system::error_code;
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;
using namespace std::chrono_literals;

class MusicUpload : public std::enable_shared_from_this<MusicUpload>
{
public:
  MusicUpload(
    beast::tcp_stream stream, beast::flat_buffer buffer,
    http::request_parser<http::string_body> && parser, std::shared_ptr<MusicLibrary> library)
  : stream_(std::move(stream)), buffer_(std::move(buffer)), parser_(std::move(parser)),
    library_(std::move(library)), deadline_(Clock::now() + 3min)
  {}

  void run()
  {
    try {
      upload_ = library_->begin(std::string(parser_.get()["X-Track-Name"]));
    } catch (const MusicError & error) {
      send(error.status, {{"error", error.what()}});
      return;
    }
    if (beast::iequals(parser_.get()[http::field::expect], "100-continue")) {
      interim_.version(parser_.get().version());
      interim_.result(http::status::continue_);
      stream_.expires_after(5s);
      http::async_write(stream_, interim_, [self = shared_from_this()](Error error, std::size_t) {
        if (!error) {
          self->read();
        }
      });
      return;
    }
    read();
  }

private:
  void read()
  {
    if (parser_.is_done()) {
      write(0, true);
      return;
    }
    auto & body = parser_.get().body();
    body.data = chunk_.data();
    body.size = chunk_.size();
    stream_.expires_at(std::min(deadline_, Clock::now() + 10s));
    http::async_read_some(stream_, buffer_, parser_,
      [self = shared_from_this()](Error error, std::size_t) {
        if (error == http::error::body_limit) {
          self->upload_.reset();
          self->send(http::status::payload_too_large, {{"error", "Uploads must be 64 MiB or smaller"}});
        } else if (error && error != http::error::need_buffer) {
          if (error != beast::error::timeout && error != http::error::partial_message &&
            error != http::error::end_of_stream && error != net::error::connection_reset)
          {
            self->upload_.reset();
            self->send(http::status::bad_request, {{"error", "Invalid upload body"}});
          }
        } else {
          self->write(self->chunk_.size() - self->parser_.get().body().size, self->parser_.is_done());
        }
      });
  }

  void write(std::size_t size, bool done)
  {
    net::post(library_->worker(), [self = shared_from_this(), size, done] {
      auto status = http::status::created;
      Json result;
      try {
        self->upload_->write(self->chunk_.data(), size);
        if (done) {
          result = self->upload_->finish();
        }
      } catch (const MusicError & error) {
        status = error.status;
        result = {{"error", error.what()}};
      } catch (const std::exception &) {
        status = http::status::internal_server_error;
        result = {{"error", "Could not save the track"}};
      }
      if (!result.is_null()) {
        self->upload_.reset();
      }
      net::post(self->stream_.get_executor(), [self, status, result = std::move(result)] {
        if (result.is_null()) {
          self->read();
        } else {
          self->send(status, result);
        }
      });
    });
  }

  void send(http::status status, const Json & body)
  {
    response_.version(parser_.get().version());
    response_.result(status);
    response_.set(http::field::content_type, "application/json");
    response_.set(http::field::cache_control, "no-store");
    response_.keep_alive(false);
    response_.body() = body.dump();
    response_.prepare_payload();
    stream_.expires_after(5s);
    http::async_write(stream_, response_, [self = shared_from_this()](Error, std::size_t) {});
  }

  beast::tcp_stream stream_;
  beast::flat_buffer buffer_;
  http::request_parser<http::buffer_body> parser_;
  std::shared_ptr<MusicLibrary> library_;
  std::unique_ptr<MusicLibrary::Upload> upload_;
  Clock::time_point deadline_;
  std::array<char, 64 * 1024> chunk_{};
  http::response<http::empty_body> interim_;
  http::response<http::string_body> response_;
};
}

void upload_music(
  boost::beast::tcp_stream stream, boost::beast::flat_buffer buffer,
  boost::beast::http::request_parser<boost::beast::http::string_body> && parser,
  std::shared_ptr<MusicLibrary> library)
{
  std::make_shared<MusicUpload>(std::move(stream), std::move(buffer), std::move(parser),
    std::move(library))->run();
}
