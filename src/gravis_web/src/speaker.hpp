#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include <rclcpp/logger.hpp>

class Speaker
{
public:
  static constexpr unsigned rate = 16000;
  static constexpr std::size_t samples = rate / 50;
  using Frame = std::array<unsigned char, samples * 2>;
  enum class State {opening, ready, failed};

  Speaker(std::string device, rclcpp::Logger logger);
  ~Speaker();

  bool claim(uint64_t session);
  State state(uint64_t session);
  void enqueue(uint64_t session, Frame frame);
  void release(uint64_t session);

private:
  using Clock = std::chrono::steady_clock;
  struct Pending
  {
    Frame frame;
    Clock::time_point received;
  };

  void run();
  int play(uint64_t session);

  const std::string device_;
  const rclcpp::Logger logger_;
  std::mutex mutex_;
  std::condition_variable changed_;
  std::deque<Pending> queue_;
  uint64_t owner_ = 0;
  State state_ = State::opening;
  bool stopping_ = false;
  std::thread worker_;
};
