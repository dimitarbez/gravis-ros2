#include "talk.hpp"

#include <chrono>
#include <string>
#include <utility>

#include <boost/asio/buffer.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/websocket.hpp>

#include "speaker.hpp"

namespace {
namespace net = boost::asio;
namespace beast = boost::beast;
namespace ws = beast::websocket;
using tcp = net::ip::tcp;
using Error = boost::system::error_code;
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
using namespace std::chrono_literals;

class Talk final : public std::enable_shared_from_this<Talk>
{
public:
  Talk(beast::tcp_stream stream, std::shared_ptr<Speaker> speaker, uint64_t session)
  : socket_(std::move(stream)), timer_(socket_.get_executor()), speaker_(std::move(speaker)),
    session_(session)
  {}

  ~Talk() {speaker_->release(session_);}

  void run(const TalkRequest & request)
  {
    beast::get_lowest_layer(socket_).expires_never();
    socket_.set_option(ws::stream_base::timeout::suggested(beast::role_type::server));
    socket_.read_message_max(Speaker::Frame{}.size());
    socket_.async_accept(request, [self = shared_from_this()](Error error) {
      if (error) {
        return;
      }
      if (!self->speaker_->claim(self->session_)) {
        self->end_with("busy");
        return;
      }
      self->deadline_ = Clock::now() + 2s;
      self->watch();
    });
  }

private:
  void watch()
  {
    const auto state = speaker_->state(session_);
    if (state == Speaker::State::failed) {
      end_with("unavailable");
    } else if (!ready_ && state == Speaker::State::ready) {
      reply("ready", [self = shared_from_this()](Error error) {
        if (error) {
          self->finish();
        } else {
          self->ready_ = true;
          self->deadline_ = Clock::now() + 400ms;
          self->next_pulse_ = Clock::now() + 160ms;
          self->read();
          self->watch();
        }
      });
    } else if (Clock::now() >= deadline_) {
      end_with(ready_ ? "timeout" : "unavailable");
    } else if (ready_ && Clock::now() >= next_pulse_) {
      next_pulse_ = Clock::now() + 160ms;
      reply("live", [self = shared_from_this()](Error error) {
        if (error) {
          self->finish();
        } else if (!self->ending_) {
          self->watch();
        }
      });
    } else {
      timer_.expires_after(20ms);
      timer_.async_wait([self = shared_from_this()](Error error) {
        if (!error && !self->ending_) {
          self->watch();
        }
      });
    }
  }

  void read()
  {
    socket_.async_read(buffer_, [self = shared_from_this()](Error error, std::size_t size) {
      if (self->ending_) {
        return;
      }
      Speaker::Frame frame;
      if (error || self->socket_.got_text() || size != frame.size()) {
        self->finish();
        return;
      }
      const auto now = Clock::now();
      if (now >= self->deadline_) {
        self->finish();
        return;
      }
      net::buffer_copy(net::buffer(frame), self->buffer_.data());
      self->buffer_.consume(size);
      self->speaker_->enqueue(self->session_, std::move(frame));
      self->deadline_ = now + 400ms;
      self->read();
    });
  }

  template<typename Handler>
  void reply(const char * state, Handler handler)
  {
    output_ = std::string{"{\"state\":\""} + state + "\"}";
    socket_.text(true);
    socket_.async_write(net::buffer(output_), [handler = std::move(handler)](Error error, std::size_t) {
      handler(error);
    });
  }

  void end_with(const char * state)
  {
    ending_ = true;
    speaker_->release(session_);
    timer_.cancel();
    reply(state, [self = shared_from_this()](Error) {self->finish();});
  }

  void finish()
  {
    ending_ = true;
    speaker_->release(session_);
    timer_.cancel();
    Error ignored;
    auto & socket = beast::get_lowest_layer(socket_).socket();
    socket.shutdown(tcp::socket::shutdown_send, ignored);
    socket.close(ignored);
  }

  ws::stream<beast::tcp_stream> socket_;
  net::steady_timer timer_;
  std::shared_ptr<Speaker> speaker_;
  uint64_t session_;
  Time deadline_{};
  Time next_pulse_{};
  bool ready_ = false;
  bool ending_ = false;
  beast::flat_buffer buffer_;
  std::string output_;
};

}

void accept_talk(
  boost::beast::tcp_stream stream, const TalkRequest & request,
  std::shared_ptr<Speaker> speaker, uint64_t session)
{
  std::make_shared<Talk>(std::move(stream), std::move(speaker), session)->run(request);
}
