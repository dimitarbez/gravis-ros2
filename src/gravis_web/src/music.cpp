#include "music.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <csignal>
#include <sstream>
#include <vector>
#include <thread>

#include <boost/asio/post.hpp>
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <nlohmann/json.hpp>
#include <spawn.h>
#include <sys/wait.h>

extern char ** environ;

namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
using Status = boost::beast::http::status;
using namespace std::chrono_literals;
constexpr uint64_t max_tracks = 100;
constexpr uint64_t max_library_bytes = 2ULL * 1024 * 1024 * 1024;
constexpr uint64_t max_track_bytes = 20 * 60 * Speaker::music_rate * Speaker::music_frame_bytes;

Json describe(const Speaker::Track & track)
{
  return {
    {"id", track.id}, {"name", track.name},
    {"duration", static_cast<double>(track.frames) / Speaker::music_rate}};
}

int hex(char ch)
{
  if (ch >= '0' && ch <= '9') {
    return ch - '0';
  }
  if (ch >= 'a' && ch <= 'f') {
    return ch - 'a' + 10;
  }
  if (ch >= 'A' && ch <= 'F') {
    return ch - 'A' + 10;
  }
  return -1;
}

std::string decode_name(const std::string & encoded)
{
  const MusicError invalid(Status::bad_request, "Invalid audio filename");
  std::string name;
  for (std::size_t i = 0; i < encoded.size(); ++i) {
    unsigned char ch = encoded[i];
    if (ch == '%') {
      if (i + 2 >= encoded.size() || hex(encoded[i + 1]) < 0 || hex(encoded[i + 2]) < 0) {
        throw invalid;
      }
      ch = static_cast<unsigned char>(hex(encoded[i + 1]) * 16 + hex(encoded[i + 2]));
      i += 2;
    }
    if (ch < 32 || ch == 127 || ch == '/' || ch == '\\') {
      throw invalid;
    }
    name += static_cast<char>(ch);
  }
  if (name.empty() || name.size() > 255) {
    throw invalid;
  }
  try {
    Json(name).dump();  // Validate UTF-8 before storing or broadcasting the name.
  } catch (const Json::exception &) {
    throw invalid;
  }
  return name;
}

const char * input_format(const std::string & name)
{
  auto extension = fs::path(name).extension().string();
  std::transform(extension.begin(), extension.end(), extension.begin(),
    [](unsigned char ch) {return std::tolower(ch);});
  if (extension == ".mp3") {return "mp3";}
  if (extension == ".wav") {return "wav";}
  if (extension == ".m4a") {return "mov";}
  if (extension == ".flac") {return "flac";}
  if (extension == ".ogg") {return "ogg";}
  throw MusicError(Status::unsupported_media_type, "Choose an MP3, WAV, M4A, FLAC, or Ogg file");
}

bool valid_id(const std::string & id)
{
  boost::uuids::uuid uuid;
  std::istringstream stream(id);
  return id.size() == 36 && (stream >> uuid) && boost::uuids::to_string(uuid) == id;
}

void remove_temp(const fs::path & path)
{
  std::error_code ignored;
  fs::remove_all(path, ignored);
}

int convert(
  const fs::path & source, const fs::path & output, const char * format, uint64_t max_bytes,
  const std::atomic<bool> & stopping)
{
  // Force an audio demuxer and local file I/O. Never interpret filenames as options or commands.
  std::vector<std::string> args{
    "ffmpeg", "-v", "error", "-nostdin", "-xerror", "-err_detect", "explode",
    "-protocol_whitelist", "file", "-threads", "1", "-f", format, "-i", source.string(),
    "-map", "0:a:0", "-filter_threads", "1", "-ac", "2", "-ar", "48000",
    "-t", "1200.001", "-fs", std::to_string(max_bytes),
    "-c:a", "pcm_s16le", "-f", "s16le", output.string()};
  std::vector<char *> argv;
  for (auto & arg : args) {
    argv.push_back(arg.data());
  }
  argv.push_back(nullptr);
  pid_t child;
  if (posix_spawnp(&child, argv[0], nullptr, nullptr, argv.data(), environ) != 0) {
    throw MusicError(Status::service_unavailable, "Audio conversion unavailable");
  }

  const auto deadline = std::chrono::steady_clock::now() + 3min;
  int status = 0;
  while (true) {
    const auto result = waitpid(child, &status, WNOHANG);
    if (result == child) {
      return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
    if (result < 0 && errno != EINTR) {
      throw MusicError(Status::service_unavailable, "Audio conversion unavailable");
    }
    if (stopping || std::chrono::steady_clock::now() >= deadline) {
      kill(child, SIGKILL);
      while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
      throw MusicError(Status::service_unavailable, "Audio conversion interrupted");
    }
    std::this_thread::sleep_for(20ms);
  }
}
}

MusicLibrary::MusicLibrary(fs::path root) : root_(fs::absolute(root))
{
  std::error_code error;
  fs::create_directories(root_, error);
  for (auto entry = fs::directory_iterator(root_, error); !error && entry != fs::directory_iterator();
    entry.increment(error))
  {
    const auto id = entry->path().filename().string();
    if (id.rfind(".upload-", 0) == 0 || id.rfind(".delete-", 0) == 0) {
      remove_temp(entry->path());
      continue;
    }
    if (!valid_id(id)) {
      continue;
    }
    const auto pcm = entry->path() / "audio.pcm";
    std::error_code file_error;
    const auto size = fs::file_size(pcm, file_error);
    std::ifstream metadata(entry->path() / "track.json");
    if (file_error || size == 0 || size > max_track_bytes || size % Speaker::music_frame_bytes != 0 ||
      !metadata)
    {
      continue;
    }
    const auto info = Json::parse(metadata, nullptr, false);
    if (info.is_object() && info.contains("name") && info["name"].is_string()) {
      tracks_.emplace(id, Speaker::Track{
        id, info["name"].get<std::string>(), pcm, size / Speaker::music_frame_bytes});
      bytes_ += size;
    }
  }
  available_ = !error;
}

Json MusicLibrary::list()
{
  std::lock_guard<std::mutex> guard(mutex_);
  if (!available_) {
    throw MusicError(Status::service_unavailable, "Music storage unavailable");
  }
  auto items = Json::array();
  for (const auto & [id, track] : tracks_) {
    items.push_back(describe(track));
  }
  return {{"tracks", std::move(items)}, {"revision", revision_}};
}

uint64_t MusicLibrary::revision()
{
  std::lock_guard<std::mutex> guard(mutex_);
  return revision_;
}

Speaker::Track MusicLibrary::track(const std::string & id)
{
  std::lock_guard<std::mutex> guard(mutex_);
  const auto found = tracks_.find(id);
  if (found == tracks_.end()) {
    throw MusicError(Status::not_found, "Track not found");
  }
  return found->second;
}

void MusicLibrary::erase(const std::string & id, Speaker * speaker)
{
  std::lock_guard<std::mutex> guard(mutex_);
  const auto found = tracks_.find(id);
  if (found == tracks_.end()) {
    throw MusicError(Status::not_found, "Track not found");
  }
  if (speaker && speaker->snapshot().track_id == id) {
    throw MusicError(Status::conflict, "Stop the track before deleting it");
  }
  // Play and delete requests run on the same network thread.
  const auto retired = root_ / (".delete-" + id);
  std::error_code error;
  fs::rename(root_ / id, retired, error);
  if (error) {
    throw MusicError(Status::service_unavailable, "Could not delete the track");
  }
  bytes_ -= found->second.frames * Speaker::music_frame_bytes;
  tracks_.erase(found);
  ++revision_;
  boost::asio::post(worker_, [retired] {remove_temp(retired);});
}

void MusicLibrary::shutdown()
{
  stopping_ = true;
  worker_.join();
}

std::unique_ptr<MusicLibrary::Upload> MusicLibrary::begin(std::string encoded_name)
{
  auto name = decode_name(encoded_name);
  const char * format = input_format(name);
  std::lock_guard<std::mutex> guard(mutex_);
  if (!available_) {
    throw MusicError(Status::service_unavailable, "Music storage unavailable");
  }
  if (uploading_) {
    throw MusicError(Status::conflict, "Another upload is in progress");
  }
  if (tracks_.size() >= max_tracks || bytes_ >= max_library_bytes) {
    throw MusicError(Status::insufficient_storage, "Music library is full");
  }
  auto upload = std::unique_ptr<Upload>(new Upload(*this, std::move(name), format));
  uploading_ = true;
  return upload;
}

MusicLibrary::Upload::Upload(MusicLibrary & library, std::string name, const char * format)
: library_(library), name_(std::move(name)), format_(format),
  id_(boost::uuids::to_string(boost::uuids::random_generator()())),
  staging_(library_.root_ / (".upload-" + id_))
{
  std::error_code error;
  if (!fs::create_directory(staging_, error)) {
    throw MusicError(Status::insufficient_storage, "Could not allocate music storage");
  }
  source_.open(staging_ / "source", std::ios::binary | std::ios::trunc);
  if (!source_) {
    remove_temp(staging_);
    throw MusicError(Status::insufficient_storage, "Could not write the upload");
  }
}

MusicLibrary::Upload::~Upload()
{
  source_.close();
  remove_temp(staging_);
  std::lock_guard<std::mutex> guard(library_.mutex_);
  library_.uploading_ = false;
}

void MusicLibrary::Upload::write(const char * data, std::size_t size)
{
  if (!source_.write(data, size)) {
    throw MusicError(Status::insufficient_storage, "Could not write the upload. Check free space");
  }
}

Json MusicLibrary::Upload::finish()
{
  source_.close();
  if (!source_) {
    throw MusicError(Status::insufficient_storage, "Could not save the upload. Check free space");
  }
  const auto source = staging_ / "source";
  const auto output = staging_ / "audio.pcm";
  uint64_t remaining;
  {
    std::lock_guard<std::mutex> guard(library_.mutex_);
    remaining = max_library_bytes - library_.bytes_;
  }
  std::error_code error;
  const auto space = fs::space(staging_, error);
  if (error || space.available < 4096) {
    throw MusicError(Status::insufficient_storage, "Music storage is full");
  }
  const auto result = convert(source, output, format_, std::min(remaining, max_track_bytes) + 1,
    library_.stopping_);
  const auto size = fs::file_size(output, error);
  if (!error && size > max_track_bytes) {
    throw MusicError(Status::payload_too_large, "Tracks must be 20 minutes or shorter");
  }
  if ((!error && size > remaining) || (result != 0 && fs::space(staging_, error).available < 4096)) {
    throw MusicError(Status::insufficient_storage, "Music storage is full");
  }
  if (result != 0 || error || size == 0 || size % Speaker::music_frame_bytes != 0) {
    throw MusicError(Status::unprocessable_entity, "Could not decode this audio file");
  }
  fs::remove(source, error);
  if (error) {
    throw MusicError(Status::service_unavailable, "Could not publish the track");
  }
  std::ofstream metadata(staging_ / "track.json");
  metadata << Json{{"name", name_}}.dump();
  metadata.close();
  if (!metadata) {
    throw MusicError(Status::insufficient_storage, "Could not save track details");
  }
  Speaker::Track track{id_, name_, library_.root_ / id_ / "audio.pcm",
    size / Speaker::music_frame_bytes};
  const auto response = describe(track);
  std::lock_guard<std::mutex> guard(library_.mutex_);
  // Preallocate the index entry so publication and the in-memory index change together.
  const auto entry = library_.tracks_.emplace(id_, track);
  if (!entry.second) {
    throw MusicError(Status::service_unavailable, "Could not publish the track");
  }
  fs::rename(staging_, library_.root_ / id_, error);
  if (error) {
    library_.tracks_.erase(entry.first);
    throw MusicError(Status::service_unavailable, "Could not publish the track");
  }
  library_.bytes_ += size;
  ++library_.revision_;
  return response;
}
