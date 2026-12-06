#pragma once

#include <cstdint>
#include <memory>

#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/http/message.hpp>
#include <boost/beast/http/string_body.hpp>

class Speaker;
using TalkRequest = boost::beast::http::request<boost::beast::http::string_body>;

void accept_talk(
  boost::beast::tcp_stream stream, const TalkRequest & request,
  std::shared_ptr<Speaker> speaker, uint64_t session);
