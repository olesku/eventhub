#include "PublishedEvent.hpp"

#include <memory>
#include <string_view>
#include <utility>

#include "websocket/Compression.hpp"

namespace eventhub {

/**
 * The publication as parsed JSON.
 * Parsed on first use and shared afterwards. The result is_discarded() if the
 * publication was not valid JSON.
 */
const nlohmann::json& PublishedEvent::json() const {
  std::call_once(_parse_once, [this] {
    _json = nlohmann::json::parse(_data, nullptr, false);

    // The raw text is not needed again; release it.
    std::string{}.swap(_data);
  });

  return _json;
}

/**
 * Everything of the JSON-RPC notification that follows the subscription ID.
 * A subscriber gets {"id":<its id> followed by this text, so the part that is
 * the same for all of them is built once.
 */
const SharedPayloadPtr& PublishedEvent::websocketSuffix() const {
  std::call_once(_websocket_once, [this] {
    constexpr std::string_view prefix = R"(,"jsonrpc":"2.0","result":)";
    const auto dumped                 = json().dump();

    std::string suffix;
    suffix.reserve(prefix.size() + dumped.size() + 1);
    suffix.append(prefix);
    suffix.append(dumped);
    suffix.push_back('}');

    _websocket_suffix = std::make_shared<const SharedPayload>(std::move(suffix));
  });

  return _websocket_suffix;
}

/**
 * websocketSuffix() compressed for permessage-deflate.
 * Compressed on first use and shared by every subscriber that negotiated
 * compression. Empty if compression failed or would not make it smaller.
 */
const SharedPayloadPtr& PublishedEvent::compressedWebsocketSuffix() const {
  std::call_once(_compression_once, [this] {
    const auto& suffix = websocketSuffix()->data;
    auto compressed    = websocket::compressMessage(suffix);

    if (compressed.size() >= suffix.size()) {
      compressed.clear();
    }
    _compressed_suffix = std::make_shared<const SharedPayload>(std::move(compressed));
  });

  return _compressed_suffix;
}

} // namespace eventhub
