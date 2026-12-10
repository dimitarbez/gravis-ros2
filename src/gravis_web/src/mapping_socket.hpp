#ifndef GRAVIS_WEB_MAPPING_SOCKET_HPP
#define GRAVIS_WEB_MAPPING_SOCKET_HPP

#include <boost/beast/http.hpp>
#include <boost/beast/core/tcp_stream.hpp>

class Mapping;

void accept_mapping(
  boost::beast::tcp_stream stream,
  const boost::beast::http::request<boost::beast::http::string_body> & request,
  const Mapping & mapping);

#endif
