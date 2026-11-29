#include "websocket/Response.hpp"

#include <cstdint>
#include <string_view>
#include <utility>

#include "PublishedEvent.hpp"
#include "websocket/Compression.hpp"

namespace eventhub::websocket {
namespace {

/**
 * Write one unfragmented frame whose payload is prefix followed by suffix and
 * then body. prefix and suffix are copied. body is shared between subscribers
 * and only referred to.
 * @param conn Connection to write to.
 * @param type Frame opcode.
 * @param compressed Set RSV1, which marks a permessage-deflate payload.
 * @param prefix First part of the payload. Can be empty.
 * @param suffix Second part of the payload. Can be empty.
 * @param uncompressedSize Size of the payload before compression, for the
 *                         metrics. Ignored unless compressed is set.
 * @param body Shared last part of the payload, or nullptr.
 */
void sendFrame(Connection& conn, FrameType type, bool compressed, std::string_view prefix, std::string_view suffix,
               std::size_t uncompressedSize = 0, SharedPayloadPtr body = nullptr) {
  const std::uint64_t size = prefix.size() + suffix.size() + (body ? body->data.size() : 0);
  char header[10];

  // FIN is always set. Server frames are not masked.
  header[0] = static_cast<char>(0x80 | (compressed ? 0x40 : 0) | static_cast<std::uint8_t>(type));

  // The length takes 7 bits, or 16 or 64 bits in network byte order when it
  // doesn't fit.
  std::size_t headerSize = 2;
  if (size < 126) {
    header[1] = static_cast<char>(size);
  } else if (size <= 65535) {
    header[1] = 126;
    header[2] = static_cast<char>(size >> 8);
    header[3] = static_cast<char>(size);
    headerSize = 4;
  } else {
    header[1] = 127;
    for (unsigned i = 0; i < 8; ++i) {
      header[2 + i] = static_cast<char>(size >> (56 - 8 * i));
    }
    headerSize = 10;
  }

  conn.write({std::string_view(header, headerSize), prefix, suffix}, std::move(body));

  // Only data messages count; control frames are not application data.
  if (type == FrameType::TEXT_FRAME || type == FrameType::BINARY_FRAME) {
    conn.countWebSocketSent(size, compressed ? uncompressedSize : size);
  }
}

} // namespace

/**
 * Send data as a single uncompressed frame.
 * @param conn Connection to send to.
 * @param data Frame payload.
 * @param frameType Frame opcode.
 */
void Response::sendData(ConnectionPtr conn, const std::string& data, FrameType frameType) {
  sendFrame(*conn, frameType, false, {}, data);
}

/**
 * Send a data message, compressed if the client negotiated compression and
 * the message gets smaller from it.
 * @param conn Connection to send to.
 * @param data Message to send.
 * @param frameType Text or binary frame.
 */
void Response::sendCompressible(Connection& conn, const std::string& data, FrameType frameType) {
  if (conn.hasWebSocketCompression()) {
    const auto compressed = compressMessage(data);

    if (!compressed.empty() && compressed.size() < data.size()) {
      sendFrame(conn, frameType, true, {}, compressed, data.size());
      return;
    }
  }

  sendFrame(conn, frameType, false, {}, data);
}

/**
 * Send a published event to one subscriber.
 * The message is {"id":<subscription id> followed by a suffix that is the
 * same for every subscriber, and that the event builds only once.
 * @param conn Connection to send to.
 * @param id ID of the subscribe request the event belongs to.
 * @param event Event to send.
 */
void Response::sendEvent(Connection& conn, const jsonrpcpp::Id& id, const PublishedEvent& event) {
  const auto prefix  = R"({"id":)" + id.to_json().dump();
  const auto& suffix = event.websocketSuffix();
  const auto size    = prefix.size() + suffix->data.size();

  if (conn.hasWebSocketCompression()) {
    const auto& compressed = event.compressedWebsocketSuffix();

    // Worth it only if the result, with the stored prefix, is smaller.
    if (!compressed->data.empty() && compressed->data.size() + storedPrefixOverhead(prefix.size()) < suffix->data.size()) {
      // Store the subscriber-specific ID in byte-aligned blocks so every
      // subscriber can use the same compressed, context-independent suffix.
      sendFrame(conn, FrameType::TEXT_FRAME, true, encodeStoredPrefix(prefix), {}, size, compressed);
      return;
    }
  }

  sendFrame(conn, FrameType::TEXT_FRAME, false, prefix, {}, 0, suffix);
}

} // namespace eventhub::websocket
