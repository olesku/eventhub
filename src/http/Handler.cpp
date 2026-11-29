#include <string.h>
#include <openssl/sha.h>
#include <algorithm>
#include <sstream>
#include <string>
#include <memory>

#include "Common.hpp"
#include "Config.hpp"
#include "HandlerContext.hpp"
#include "Server.hpp"
#include "Util.hpp"
#include "http/Handler.hpp"
#include "http/Request.hpp"
#include "http/Types.hpp"
#include "http/Response.hpp"
#include "metrics/JsonRenderer.hpp"
#include "metrics/PrometheusRenderer.hpp"
#include "sse/Handler.hpp"
#include "websocket/Compression.hpp"
#include "AccessController.hpp"
#include "Connection.hpp"

namespace eventhub {
namespace http {
namespace {

// RFC 6455 section 4.2.1: the value of the Upgrade header is matched without
// regard to case, so "WebSocket" is as valid as "websocket".
bool isWebSocketUpgrade(const Request& request) {
  std::string upgrade = request.header("upgrade");
  return Util::strToLower(upgrade) == "websocket";
}

// Whether the Accept header asks for Server-Sent Events. Media types are
// case-insensitive, and the header may list several of them, each with
// parameters: "Text/Event-Stream;q=0.9, application/json". A wildcard such as
// "*/*" does not count; the client has to name the type.
bool acceptsEventStream(const Request& request) {
  std::string accept = request.header("accept");
  Util::strToLower(accept);

  std::size_t start = 0;
  while (start <= accept.size()) {
    auto end = accept.find(',', start);
    if (end == std::string::npos) {
      end = accept.size();
    }

    // Drop parameters, then the whitespace around the media type.
    const auto type  = accept.substr(start, std::min(accept.find(';', start), end) - start);
    const auto first = type.find_first_not_of(" \t");
    if (first != std::string::npos && type.substr(first, type.find_last_not_of(" \t") - first + 1) == "text/event-stream") {
      return true;
    }

    start = end + 1;
  }

  return false;
}

} // namespace

void Handler::handleRequest(HandlerContext&& ctx, const Request& request) {
  _handlePath(ctx, request);
}

void Handler::handleError(HandlerContext&& ctx, ParseError error) {
  (void)error;
  ctx.connection()->shutdown();
}

void Handler::_handlePath(HandlerContext& ctx, const Request& request) {
  std::string method = request.method();
  Util::strToLower(method);

  // Only allow get and options requests.
  // Answer with CORS headers on options request.
  if (method == "options") {
    Response response(204);
    _setCorsHeaders(request, response);
    response.setHeader("Access-Control-Allow-Methods", "GET, OPTIONS");
    response.setHeader("Connection", "close");

    ctx.connection()->write(response.get());
    ctx.connection()->shutdownAfterFlush();
    return;
  } else if (method != "get") {
    Response response(405, "<h1>405 Method not allowed</h1>\r\n");
    response.setHeader("Connection", "close");

    ctx.connection()->write(response.get());
    ctx.connection()->shutdownAfterFlush();
    return;
  }

  // Healthcheck endpoint.
  if (request.path() == "/healthz") {
    Response response(200);
    _setCorsHeaders(request, response);
    response.setHeader("Content-Type", "application/json");
    response.setHeader("Connection", "close");
    response.setBody("{ \"status\": \"ok\" }\r\n");

    ctx.connection()->write(response.get());
    ctx.connection()->shutdownAfterFlush();
    return;
  }

  // Metrics endpoint.
  if (request.path() == "/metrics" || request.path() == "/metrics/") {
    Response response(200);
    _setCorsHeaders(request, response);
    response.setHeader("Connection", "close");

    std::string m;
    if (request.queryParameter("format") == "json") {
      m = metrics::JsonRenderer::RenderMetrics(ctx.server());
      response.setHeader("Content-Type", "application/json");
    } else {
      response.setHeader("Content-Type", "text/plain");
      m = metrics::PrometheusRenderer::RenderMetrics(ctx.server());
    }

    response.setBody(m);

    ctx.connection()->write(response.get());
    ctx.connection()->shutdownAfterFlush();
    return;
  }

  // Check authorization.
  std::string authToken;

  if (!request.header("authorization").empty()) {
    authToken = request.header("authorization");
  } else if (!request.queryParameter("auth").empty()) {
    authToken = Util::uriDecode(request.queryParameter("auth"));
  } else if (!ctx.server()->config().get<bool>("disable_auth")) {
    _badRequest(ctx, "No authentication token was given.", 401);
    return;
  }

  if (!ctx.connection()->getAccessController()->authenticate(authToken, ctx.server()->config().get<std::string>("jwt_secret"))) {
    _badRequest(ctx, "Authentication failed.", 401);
    return;
  }

  if (acceptsEventStream(request)) {
    if (!ctx.server()->config().get<bool>("enable_sse")) {
      _badRequest(ctx, "SSE is not enabled in this setup.", 501);
      return;
    }

    sse::Handler::handleRequest(ctx, request);
  } else if (isWebSocketUpgrade(request)) {
    _websocketHandshake(ctx, request);
  } else {
    _badRequest(ctx, "Invalid request.");
    return;
  }
}

bool Handler::_websocketHandshake(HandlerContext& ctx, const Request& request) {
  const auto secWsKey = request.header("sec-websocket-key");
  if (!isWebSocketUpgrade(request) || secWsKey.empty()) {
    _badRequest(ctx, "Invalid websocket request.");
    return false;
  }

  const std::string key = secWsKey + WS_MAGIC_STRING;
  unsigned char keySha1[SHA_DIGEST_LENGTH] = {0};

  SHA1(reinterpret_cast<const unsigned char*>(key.c_str()), key.length(), keySha1);
  const std::string secWsAccept = Util::base64Encode(keySha1, SHA_DIGEST_LENGTH);

  Response response;
  response.setStatus(101);
  response.setHeader("upgrade", "websocket");
  response.setHeader("connection", "upgrade");
  response.setHeader("sec-websocket-accept", secWsAccept);

  // Accept permessage-deflate if the client offered a variant we support.
  if (ctx.server()->config().get<bool>("enable_compression")) {
    const auto extensions  = request.header("Sec-WebSocket-Extensions");
    const auto compression = websocket::negotiateCompression(extensions);

    if (!compression.empty()) {
      response.setHeader("Sec-WebSocket-Extensions", std::string(compression));
      ctx.connection()->enableWebSocketCompression();
    }
  }

  // FIXME: We should check against a list of supported protocols here.
  if (!request.header("Sec-WebSocket-Protocol").empty()) {
    response.setHeader("Sec-WebSocket-Protocol", request.header("Sec-WebSocket-Protocol"));
  }

  ctx.connection()->write(response.get());
  ctx.connection()->setState(ConnectionState::WEBSOCKET);

  return true;
}

void Handler::_badRequest(HandlerContext& ctx, const std::string& reason, int statusCode) {
  Response response;
  std::stringstream body;

  body << "<h1>" << statusCode << " " << response.getStatusMsg(statusCode) << "</h1>\n";
  body << reason << "\r\n";

  response.setStatus(statusCode);
  response.setHeader("connection", "close");
  response.setBody(body.str());
  ctx.connection()->write(response.get());
  ctx.connection()->shutdownAfterFlush();
}

void Handler::_setCorsHeaders(const Request& request, Response& response) {
  const auto origin = request.header("Origin");

  if (origin.empty()) {
    response.setHeader("Access-Control-Allow-Origin", "*");
  } else {
    response.setHeader("Access-Control-Allow-Origin", origin);
  }
}

} // namespace http
} // namespace eventhub
