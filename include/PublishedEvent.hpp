#pragma once

#include <mutex>
#include <string>

#include "WriteQueue.hpp"
#include "jwt/json/json.hpp"

namespace eventhub {

// Shared by all workers and topic matches for one publication. Parse and
// encode only if there's a recipient for the corresponding representation.
class PublishedEvent final {
public:
  explicit PublishedEvent(const std::string& data) : _data(data) {}

  const nlohmann::json& json() const;
  // The suffixes are shared so that a write queue can keep the bytes it still
  // has to send alive without keeping the rest of the event. Never nullptr.
  const SharedPayloadPtr& websocketSuffix() const;
  // Empty when compression failed or would not save space.
  const SharedPayloadPtr& compressedWebsocketSuffix() const;

private:
  mutable std::string _data;
  mutable std::once_flag _parse_once;
  mutable nlohmann::json _json;
  mutable std::once_flag _websocket_once;
  mutable SharedPayloadPtr _websocket_suffix;
  mutable std::once_flag _compression_once;
  mutable SharedPayloadPtr _compressed_suffix;
};

} // namespace eventhub
