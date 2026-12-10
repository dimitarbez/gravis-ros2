#pragma once

#include <memory>

#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/http/string_body.hpp>
#include <boost/beast/http/parser.hpp>

class MusicLibrary;

void upload_music(
  boost::beast::tcp_stream stream, boost::beast::flat_buffer buffer,
  boost::beast::http::request_parser<boost::beast::http::string_body> && parser,
  std::shared_ptr<MusicLibrary> library);
