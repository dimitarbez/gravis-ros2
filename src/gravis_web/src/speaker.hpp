#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include <rclcpp/logger.hpp>

class Speaker
{
public:
  static constexpr unsigned rate = 16000;
  static constexpr unsigned music_rate = 48000;
  static constexpr unsigned music_frame_bytes = 4;
  static constexpr std::size_t samples = rate / 50;
  using Frame = std::array<unsigned char, samples * 2>;
  using Clock = std::chrono::steady_clock;
  enum class State {opening, ready, failed};
  enum class Result {ok, busy, track_changed, invalid_position};

  struct Track
  {
    std::string id;
    std::string name;
    std::filesystem::path pcm;
    uint64_t frames;
  };

  struct Snapshot
  {
    bool mic;
    bool horn;
    bool owns_horn;
    bool horn_busy;
    std::string track_id;
    std::string track_name;
    uint64_t playback;
    double position;
    double duration;
    const char * music_state;
    std::string error;
  };

  Speaker(std::string device, rclcpp::Logger logger);
  ~Speaker();

  bool claim(uint64_t session);
  State state(uint64_t session);
  void enqueue(uint64_t session, Frame frame);
  void release(uint64_t session);

  void horn(uint64_t session, bool press, Clock::time_point expires);
  void release_horn(uint64_t session);
  Result start_music(Track track);
  Result seek_music(const std::string & id, double position);
  void stop_music();
  Snapshot snapshot(uint64_t session = 0);

private:
  struct Pending
  {
    Frame frame;
    Clock::time_point received;
  };

  struct Playback
  {
    Track track;
    uint64_t sequence;
    uint64_t position = 0;
    std::ifstream file;
  };

  void expire_horn(Clock::time_point now);
  void run();
  int play(std::unique_lock<std::mutex> & lock);
  bool needs_pcm() const;

  const std::string device_;
  const rclcpp::Logger logger_;
  std::mutex mutex_;
  std::condition_variable changed_;
  std::deque<Pending> queue_;
  uint64_t mic_ = 0;
  State mic_state_ = State::opening;
  uint64_t horn_ = 0;
  Clock::time_point horn_expires_{};
  uint64_t music_sequence_ = 0;
  std::optional<Playback> music_;
  std::string error_;
  uint64_t sounding_horn_ = 0;
  uint64_t playing_music_ = 0;
  bool stopping_ = false;
  std::thread worker_;
};
