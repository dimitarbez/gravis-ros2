#include "speaker.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <memory>
#include <utility>

#include <alsa/asoundlib.h>
#include <rclcpp/logging.hpp>

namespace {
using namespace std::chrono_literals;
constexpr auto queue_age = 80ms;
constexpr auto frame_period = 20ms;
constexpr std::size_t queue_frames = 4;
constexpr std::size_t output_frames = Speaker::music_rate / 50;
constexpr std::size_t horn_attack_samples = Speaker::music_rate / 100;
constexpr double tau = 6.283185307179586;

void discard(snd_pcm_t * pcm)
{
  snd_pcm_drop(pcm);
  snd_pcm_close(pcm);
}

int start_immediately(snd_pcm_t * pcm)
{
  snd_pcm_sw_params_t * settings;
  snd_pcm_sw_params_alloca(&settings);
  int result = snd_pcm_sw_params_current(pcm, settings);
  if (result >= 0) {
    result = snd_pcm_sw_params_set_start_threshold(pcm, settings, 1);
  }
  return result < 0 ? result : snd_pcm_sw_params(pcm, settings);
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
  }
  changed_.notify_one();
  worker_.join();
}

bool Speaker::claim(uint64_t session)
{
  std::lock_guard<std::mutex> guard(mutex_);
  if (mic_ != 0) {
    return false;
  }
  mic_ = session;
  mic_state_ = State::opening;
  horn_ = 0;
  error_.clear();
  changed_.notify_one();
  return true;
}

Speaker::State Speaker::state(uint64_t session)
{
  std::lock_guard<std::mutex> guard(mutex_);
  return mic_ == session ? mic_state_ : State::failed;
}

void Speaker::enqueue(uint64_t session, Frame frame)
{
  std::lock_guard<std::mutex> guard(mutex_);
  if (mic_ == session && mic_state_ == State::ready) {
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
  if (mic_ == session) {
    queue_.clear();
    mic_ = 0;
    changed_.notify_one();
  }
}

void Speaker::expire_horn(Clock::time_point now)
{
  if (horn_ != 0 && now >= horn_expires_) {
    horn_ = 0;
  }
}

void Speaker::horn(uint64_t session, bool press, Clock::time_point expires)
{
  std::lock_guard<std::mutex> guard(mutex_);
  const auto now = Clock::now();
  expire_horn(now);
  if (mic_ != 0 || expires <= now) {
    return;
  }
  if (press ? horn_ != 0 : horn_ != session || expires <= horn_expires_) {
    return;
  }
  if (press) {
    horn_ = session;
    error_.clear();
  }
  horn_expires_ = expires;
  changed_.notify_one();
}

void Speaker::release_horn(uint64_t session)
{
  std::lock_guard<std::mutex> guard(mutex_);
  if (horn_ == session) {
    horn_ = 0;
    changed_.notify_one();
  }
}

Speaker::Result Speaker::start_music(Track track)
{
  std::lock_guard<std::mutex> guard(mutex_);
  if (mic_ != 0) {
    return Result::busy;
  }
  music_.emplace(Playback{std::move(track), ++music_sequence_, 0, {}});
  error_.clear();
  changed_.notify_one();
  return Result::ok;
}

Speaker::Result Speaker::seek_music(const std::string & id, double position)
{
  std::lock_guard<std::mutex> guard(mutex_);
  if (!music_ || music_->track.id != id) {
    return Result::track_changed;
  }
  const auto duration = static_cast<double>(music_->track.frames) / music_rate;
  if (!std::isfinite(position) || position < 0 || position > duration) {
    return Result::invalid_position;
  }
  music_->position = static_cast<uint64_t>(std::llround(position * music_rate));
  // A new sequence discards pending output without rewinding the requested position.
  music_->sequence = ++music_sequence_;
  changed_.notify_one();
  return Result::ok;
}

void Speaker::stop_music()
{
  std::lock_guard<std::mutex> guard(mutex_);
  music_.reset();
  error_.clear();
  changed_.notify_one();
}

Speaker::Snapshot Speaker::snapshot(uint64_t session)
{
  std::lock_guard<std::mutex> guard(mutex_);
  expire_horn(Clock::now());
  return {
    mic_ != 0, horn_ != 0 && horn_ == sounding_horn_, horn_ != 0 && horn_ == session,
    horn_ != 0 && horn_ != session,
    music_ ? music_->track.id : "", music_ ? music_->track.name : "",
    music_ ? music_->sequence : 0,
    music_ ? static_cast<double>(music_->position) / music_rate : 0,
    music_ ? static_cast<double>(music_->track.frames) / music_rate : 0,
    !music_ ? "idle" : mic_ != 0 ? "paused" :
    music_->sequence == playing_music_ ? "playing" : "opening",
    error_};
}

bool Speaker::needs_pcm() const
{
  return mic_ != 0 ? mic_state_ != State::failed : music_.has_value() || horn_ != 0;
}

void Speaker::run()
{
  std::unique_lock<std::mutex> lock(mutex_);
  while (!stopping_) {
    expire_horn(Clock::now());
    if (!needs_pcm()) {
      changed_.wait(lock);
      continue;
    }

    const int error = play(lock);
    sounding_horn_ = playing_music_ = 0;
    if (error < 0 && !stopping_) {
      error_ = "Speaker unavailable";
      horn_ = 0;
      if (mic_ != 0) {
        mic_state_ = State::failed;
        queue_.clear();
      } else {
        music_.reset();
      }
      lock.unlock();
      RCLCPP_WARN(logger_, "Speaker %s: %s", device_.c_str(), snd_strerror(error));
      lock.lock();
    }
  }
}

int Speaker::play(std::unique_lock<std::mutex> & lock)
{
  snd_pcm_t * handle = nullptr;
  lock.unlock();
  int error = snd_pcm_open(&handle, device_.c_str(), SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);
  const std::unique_ptr<snd_pcm_t, decltype(&discard)> pcm(handle, discard);
  if (error >= 0) {
    error = snd_pcm_set_params(
      handle, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, music_rate, 1, 40000);
  }
  if (error >= 0) {
    error = start_immediately(handle);
  }
  lock.lock();
  if (error < 0) {
    return error;
  }

  uint64_t current_mic = 0;
  uint64_t current_music = 0;
  uint64_t current_horn = 0;
  uint64_t horn_sample = 0;
  std::array<int16_t, output_frames * 2> output{};
  std::size_t frames = 0;
  std::size_t offset = 0;
  auto next_frame = Clock::now();
  auto packet_time = next_frame;
  while (!stopping_) {
    const auto now = Clock::now();
    expire_horn(now);
    const auto track = mic_ == 0 && music_ ? music_->sequence : 0;
    const bool switching = current_mic != mic_ || current_horn != horn_ || current_music != track;
    if (switching) {
      if (music_ && music_->sequence == current_music) {
        // Rewind the music still queued in ALSA before dropping the buffer.
        snd_pcm_sframes_t queued = 0;
        if (snd_pcm_delay(handle, &queued) == 0 && queued > 0) {
          music_->position -= std::min(music_->position, static_cast<uint64_t>(queued));
        }
      }
      if (current_horn != horn_) {
        horn_sample = 0;
      }
      sounding_horn_ = playing_music_ = 0;
      current_mic = mic_;
      current_music = track;
      current_horn = horn_;
      frames = offset = 0;
      // Keep one period queued ahead of the simulated or hardware playback clock.
      next_frame = now - frame_period;
      snd_pcm_drop(handle);
      if ((error = snd_pcm_prepare(handle)) < 0) {
        return error;
      }
    }
    if (!needs_pcm()) {
      break;
    }
    if (mic_ != 0) {
      mic_state_ = State::ready;
    }
    if (mic_ != 0 && now - packet_time >= queue_age) {
      offset = frames;
    }
    if (offset == frames) {
      if (track != 0 && music_->position == music_->track.frames) {
        snd_pcm_sframes_t queued = 0;
        if (snd_pcm_delay(handle, &queued) == 0 && queued > 0) {
          changed_.wait_until(lock, now + 5ms);
          continue;
        }
        music_.reset();
        continue;
      }
      if (mic_ == 0 && now < next_frame) {
        changed_.wait_until(lock, horn_ != 0 ? std::min(next_frame, horn_expires_) : next_frame);
        continue;
      }
      offset = 0;
      frames = output_frames;
      if (mic_ != 0) {
        while (!queue_.empty() && now - queue_.front().received >= queue_age) {
          queue_.pop_front();
        }
        if (queue_.empty()) {
          frames = 0;
          changed_.wait(lock);
          continue;
        }
        const auto packet = queue_.front();
        queue_.pop_front();
        packet_time = packet.received;
        for (std::size_t i = 0; i < frames; ++i) {
          const auto mono = i / (music_rate / rate) * 2;
          const auto value = static_cast<int16_t>(packet.frame[mono] | packet.frame[mono + 1] << 8);
          output[i * 2] = output[i * 2 + 1] = value;
        }
      } else {
        if (track != 0) {
          frames = std::min<uint64_t>(frames, music_->track.frames - music_->position);
          auto & file = music_->file;
          if (!file.is_open()) {
            file.open(music_->track.pcm, std::ios::binary);
          }
          file.seekg(music_->position * music_frame_bytes);
          if (!file.read(reinterpret_cast<char *>(output.data()), frames * music_frame_bytes)) {
            error_ = "Saved track unavailable";
            music_.reset();
            frames = 0;
            continue;
          }
        } else {
          output.fill(0);
        }
        if (horn_ != 0) {
          for (std::size_t i = 0; i < frames; ++i) {
            const double phase = tau * horn_sample / music_rate;
            const double attack = std::min(1.0, static_cast<double>(horn_sample) / horn_attack_samples);
            ++horn_sample;
            // Two pitches with upper harmonics give the horn its brassy sound.
            const double low = 540 * phase;
            const double high = 675 * phase;
            const double low_tone = 7500 * std::sin(low) +
              2300 * std::sin(2 * low) + 1100 * std::sin(3 * low);
            const double high_tone = 5500 * std::sin(high) +
              1700 * std::sin(2 * high) + 800 * std::sin(3 * high);
            const auto tone = static_cast<int>(attack * (low_tone + high_tone));
            output[i * 2] = static_cast<int16_t>(tone + output[i * 2] / 4);
            output[i * 2 + 1] = static_cast<int16_t>(tone + output[i * 2 + 1] / 4);
          }
        }
      }
      next_frame = std::max(next_frame + frame_period, now);
    }

    const auto count = snd_pcm_writei(handle, output.data() + offset * 2, frames - offset);
    if (count > 0) {
      if (error_ == "Speaker unavailable") {
        error_.clear();
      }
      sounding_horn_ = horn_;
      playing_music_ = track;
      offset += static_cast<std::size_t>(count);
      if (track != 0) {
        music_->position += static_cast<uint64_t>(count);
      }
    } else if (count == -EPIPE) {
      if ((error = snd_pcm_prepare(handle)) < 0) {
        return error;
      }
      changed_.wait_until(lock, now + 5ms);
    } else if (count == 0 || count == -EAGAIN) {
      changed_.wait_until(lock, horn_ != 0 ? std::min(now + 5ms, horn_expires_) : now + 5ms);
    } else {
      return static_cast<int>(count);
    }
  }
  return 0;
}
