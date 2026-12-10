#pragma once

#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>

#include <boost/asio/thread_pool.hpp>
#include <boost/beast/http/status.hpp>
#include <nlohmann/json_fwd.hpp>

#include "speaker.hpp"

struct MusicError : std::runtime_error
{
  MusicError(boost::beast::http::status status, const char * message)
  : std::runtime_error(message), status(status) {}
  boost::beast::http::status status;
};

class MusicLibrary
{
public:
  static constexpr uint64_t max_upload_bytes = 64 * 1024 * 1024;

  explicit MusicLibrary(std::filesystem::path root);
  nlohmann::json list();
  uint64_t revision();
  Speaker::Track track(const std::string & id);
  void erase(const std::string & id, Speaker * speaker);
  void shutdown();

  class Upload
  {
  public:
    ~Upload();
    void write(const char * data, std::size_t size);
    nlohmann::json finish();

  private:
    friend class MusicLibrary;
    Upload(MusicLibrary & library, std::string name, const char * format);

    MusicLibrary & library_;
    const std::string name_;
    const char * format_;
    const std::string id_;
    const std::filesystem::path staging_;
    std::ofstream source_;
  };

  std::unique_ptr<Upload> begin(std::string encoded_name);
  boost::asio::thread_pool & worker() {return worker_;}

private:
  const std::filesystem::path root_;
  std::mutex mutex_;
  std::map<std::string, Speaker::Track> tracks_;
  uint64_t bytes_ = 0;
  uint64_t revision_ = 0;
  bool uploading_ = false;
  bool available_ = false;
  std::atomic<bool> stopping_{false};
  boost::asio::thread_pool worker_{1};
};
