#include "speaker.hpp"

#include <cerrno>
#include <memory>
#include <utility>

#include <alsa/asoundlib.h>
#include <rclcpp/logging.hpp>

namespace {
using namespace std::chrono_literals;
constexpr auto queue_age = 80ms;
constexpr std::size_t queue_frames = 4;

void discard(snd_pcm_t * pcm)
{
  snd_pcm_drop(pcm);
  snd_pcm_close(pcm);
}
}

Speaker::Speaker(std::string device, rclcpp::Logger logger)
: device_(std::move(device)), logger_(std::move(logger)), worker_([this] {run();})
{}

Speaker::~Speaker()
{
  {
    std::lock_guard<std::mutex> guard(mutex_);
    stopping_ = true;
    owner_ = 0;
  }
  changed_.notify_one();
  worker_.join();
}

bool Speaker::claim(uint64_t session)
{
  std::lock_guard<std::mutex> guard(mutex_);
  if (owner_ != 0) {
    return false;
  }
  owner_ = session;
  state_ = State::opening;
  changed_.notify_one();
  return true;
}

Speaker::State Speaker::state(uint64_t session)
{
  std::lock_guard<std::mutex> guard(mutex_);
  return owner_ == session ? state_ : State::failed;
}

void Speaker::enqueue(uint64_t session, Frame frame)
{
  std::lock_guard<std::mutex> guard(mutex_);
  if (owner_ == session && state_ == State::ready) {
    if (queue_.size() == queue_frames) {
      queue_.pop_front();
    }
    queue_.push_back({std::move(frame), Clock::now()});
    changed_.notify_one();
  }
}

void Speaker::release(uint64_t session)
{
  std::lock_guard<std::mutex> guard(mutex_);
  if (owner_ == session) {
    queue_.clear();
    owner_ = 0;
    changed_.notify_one();
  }
}

void Speaker::run()
{
  std::unique_lock<std::mutex> lock(mutex_);
  while (!stopping_) {
    changed_.wait(lock, [this] {return stopping_ || owner_ != 0;});
    if (stopping_) {
      return;
    }
    const auto session = owner_;
    lock.unlock();
    const int error = play(session);
    lock.lock();
    if (error < 0 && owner_ == session) {
      state_ = State::failed;
      lock.unlock();
      RCLCPP_WARN(logger_, "Speaker %s: %s", device_.c_str(), snd_strerror(error));
      lock.lock();
      changed_.wait(lock, [this, session] {return owner_ != session;});
    }
  }
}

int Speaker::play(uint64_t session)
{
  snd_pcm_t * handle = nullptr;
  int error = snd_pcm_open(&handle, device_.c_str(), SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);
  if (error < 0) {
    return error;
  }
  const std::unique_ptr<snd_pcm_t, decltype(&discard)> pcm(handle, discard);
  error = snd_pcm_set_params(
    handle, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 1, rate, 1, 40000);
  if (error < 0) {
    return error;
  }

  std::unique_lock<std::mutex> lock(mutex_);
  if (owner_ != session) {
    return 0;
  }
  state_ = State::ready;
  while (owner_ == session) {
    changed_.wait(lock, [this, session] {return owner_ != session || !queue_.empty();});
    if (owner_ != session) {
      break;
    }
    const auto packet = queue_.front();
    queue_.pop_front();
    std::size_t offset = 0;
    while (owner_ == session && offset < samples && Clock::now() - packet.received < queue_age) {
      lock.unlock();
      const auto count = snd_pcm_writei(handle, packet.frame.data() + offset * 2, samples - offset);
      // Recover an underrun without waiting on a suspended or disconnected device.
      error = count == -EPIPE ? snd_pcm_prepare(handle) : 0;
      lock.lock();
      if (count > 0) {
        offset += static_cast<std::size_t>(count);
      } else if (count == 0 || count == -EAGAIN || (count == -EPIPE && error == 0)) {
        changed_.wait_for(lock, 5ms, [this, session] {return owner_ != session;});
      } else {
        return error < 0 ? error : static_cast<int>(count);
      }
    }
  }
  return 0;
}
