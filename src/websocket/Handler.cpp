#include <spdlog/logger.h>
#include <functional>
#include <string>
#include <exception>
#include <memory>

#include "websocket/Handler.hpp"
#include "Connection.hpp"
#include "HandlerContext.hpp"
#include "RPCHandler.hpp"
#include "jsonrpc/jsonrpcpp.hpp"
#include "websocket/Response.hpp"
#include "websocket/Types.hpp"
#include "Logger.hpp"

namespace eventhub {
namespace websocket {

/**
 * Process incoming websocket requests and call the correct handlers.
 * @param frameType WebSocket message or control frame type.
 * @param data Request data.
 * @param ctx HandlerContext (server, worker, client).
 */
void Handler::handleMessage(HandlerContext&& ctx, FrameType frameType, const std::string& data) {
#ifdef EVENTHUB_ECHO_MODE
  // Data messages are sent back as they are, which is what the Autobahn
  // testsuite expects. Control frames behave as usual.
  if (frameType == FrameType::TEXT_FRAME || frameType == FrameType::BINARY_FRAME) {
    Response::sendCompressible(*ctx.connection(), data, frameType);
    return;
  }
#endif

  switch (frameType) {
    case FrameType::TEXT_FRAME:
      _handleTextFrame(ctx, data);
      break;

    case FrameType::BINARY_FRAME:
      // Not supported yet.
      break;

    case FrameType::PING_FRAME:
      Response::sendData(ctx.connection(), data, FrameType::PONG_FRAME);
      break;

    case FrameType::PONG_FRAME:
      break;

    case FrameType::CLOSE_FRAME:
      Response::sendData(ctx.connection(), data, FrameType::CLOSE_FRAME);
      ctx.connection()->shutdownAfterFlush();
      break;

    case FrameType::CONTINUATION_FRAME:
      break;
  }
}

void Handler::handleError(HandlerContext&& ctx, ParserError error) {
  if (error == ParserError::INFLATION_LIMIT_EXCEEDED) {
    ctx.connection()->countInflationLimitRejected();
  }

  if (error == ParserError::MESSAGE_TOO_BIG || error == ParserError::INFLATION_LIMIT_EXCEEDED) {
    // A legitimate client can hit the size limits, and all it sees is the
    // close code. Make the reason visible to the operator.
    LOG->warn("WebSocket error from {}: {}. Closing connection.", ctx.connection()->getIP(), errorMessage(error));
  } else {
    LOG->debug("WebSocket error from {}: {}. Closing connection.", ctx.connection()->getIP(), errorMessage(error));
  }
  std::uint16_t closeCode = 1002; // Protocol error.
  if (error == ParserError::MESSAGE_TOO_BIG || error == ParserError::INFLATION_LIMIT_EXCEEDED) {
    closeCode = 1009;
  } else if (error == ParserError::INVALID_UTF8 || error == ParserError::INVALID_COMPRESSED_PAYLOAD) {
    closeCode = 1007;
  }
  const std::string payload{static_cast<char>(closeCode >> 8), static_cast<char>(closeCode & 0xff)};
  Response::sendData(ctx.connection(), payload, FrameType::CLOSE_FRAME);
  ctx.connection()->shutdownAfterFlush();
}

/**
 * Handle a complete websocket text message.
 */
void Handler::_handleTextFrame(HandlerContext& ctx, const std::string& data) {
  thread_local jsonrpcpp::Parser parser;
  jsonrpcpp::entity_ptr entity;

  try {
    entity = parser.parse(data);
  } catch (std::exception& e) {
    LOG->debug("Failed to parse RPC request from {}: {}.", ctx.connection()->getIP(), e.what());
    Response::sendData(ctx.connection(),
                       jsonrpcpp::Response(jsonrpcpp::InvalidRequestException("Invalid request")).to_json().dump(),
                       websocket::FrameType::TEXT_FRAME);
    return;
  }

  if (entity && entity->is_request()) {
    auto req = std::dynamic_pointer_cast<jsonrpcpp::Request>(entity);
    try {
      auto handler = RPCHandler::getHandler(req->method());
      handler(ctx, req);
    } catch (std::exception& e) {
      LOG->debug("Invalid RPC method called by '{}': {}.", ctx.connection()->getIP(), e.what());
      Response::sendData(ctx.connection(),
                         jsonrpcpp::Response(jsonrpcpp::MethodNotFoundException(*req)).to_json().dump(),
                         websocket::FrameType::TEXT_FRAME);
    }
  } else {
    LOG->debug("Invalid RPC request by {}.", ctx.connection()->getIP());
    Response::sendData(ctx.connection(),
                       jsonrpcpp::Response(jsonrpcpp::InvalidRequestException("Invalid request")).to_json().dump(),
                       websocket::FrameType::TEXT_FRAME);
  }
}

} // namespace websocket
} // namespace eventhub
