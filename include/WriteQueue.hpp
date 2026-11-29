#pragma once

#include <sys/uio.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace eventhub {

// Bytes that are the same for many connections, such as the encoded part of a
// published event. Queues refer to it instead of copying it.
struct SharedPayload {
  explicit SharedPayload(std::string bytes) : data(std::move(bytes)) {}

  const std::string data;
};

using SharedPayloadPtr = std::shared_ptr<const SharedPayload>;

/**
 * Bytes waiting to be sent on one connection, in order.
 * Each element is a part of its own, optionally followed by a shared part.
 * The queue knows nothing about sockets and is not thread safe.
 */
class WriteQueue final {
public:
  // limit is the largest number of unsent bytes, shared parts included.
  explicit WriteQueue(std::size_t limit) : _limit(limit) {}

  WriteQueue(const WriteQueue&)            = delete;
  WriteQueue& operator=(const WriteQueue&) = delete;

  /**
   * Add the chunks, copied, followed by body, which is only referred to.
   * @return false if that would exceed the limit. The queue is then unchanged.
   */
  bool push(std::initializer_list<std::string_view> chunks, SharedPayloadPtr body = nullptr);

  /**
   * Point out unsent data, in order, without removing it.
   * The pointers are valid until the queue is next modified.
   * @return Number of elements of out that were filled in.
   */
  std::size_t fill(struct iovec* out, std::size_t max) const;

  // Remove the first n unsent bytes.
  void consume(std::size_t n);

  void clear();
  std::size_t bytes() const { return _bytes; }
  bool empty() const { return _bytes == 0; }

private:
  // Room for a frame header, a stored block header and {"id":N, so that a
  // typical event needs no allocation of its own.
  static constexpr std::size_t inlineSize = 64;
  // Writes without a shared part are merged into the previous element until it
  // reaches this size, so that many tiny writes, such as pongs to a client
  // that has stopped reading, don't each cost an element.
  static constexpr std::size_t mergeSize = 4096;

  struct Pending {
    std::array<char, inlineSize> head;
    std::uint8_t headSize = 0;
    std::string owned; // Used instead of head when head is too small.
    SharedPayloadPtr body;

    std::string_view own() const { return owned.empty() ? std::string_view(head.data(), headSize) : std::string_view(owned); }
    std::size_t size() const { return own().size() + (body ? body->data.size() : 0); }
    void append(std::initializer_list<std::string_view> chunks, std::size_t length);
  };

  std::deque<Pending> _pending;
  std::size_t _limit;
  std::size_t _bytes  = 0;
  std::size_t _offset = 0; // Bytes of the first element already sent.
};

} // namespace eventhub
