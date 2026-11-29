#include "WriteQueue.hpp"

#include <algorithm>

namespace eventhub {

/**
 * Append chunks, length bytes in total, to the element's own part.
 */
void WriteQueue::Pending::append(std::initializer_list<std::string_view> chunks, std::size_t length) {
  if (owned.empty() && headSize + length <= inlineSize) {
    for (const auto chunk : chunks) {
      std::copy(chunk.begin(), chunk.end(), head.begin() + headSize);
      headSize += static_cast<std::uint8_t>(chunk.size());
    }
    return;
  }

  // Too big for head: move what is there over to owned.
  if (owned.empty()) {
    owned.reserve(headSize + length);
    owned.assign(head.data(), headSize);
    headSize = 0;
  }

  for (const auto chunk : chunks) {
    owned.append(chunk);
  }
}

bool WriteQueue::push(std::initializer_list<std::string_view> chunks, SharedPayloadPtr body) {
  // Subtracting as we go avoids overflowing the sum.
  std::size_t room = _limit - _bytes;
  std::size_t length = 0;

  for (const auto chunk : chunks) {
    if (chunk.size() > room) {
      return false;
    }
    room -= chunk.size();
    length += chunk.size();
  }

  if (body && body->data.size() > room) {
    return false;
  }

  const std::size_t total = length + (body ? body->data.size() : 0);
  if (total == 0) {
    return true;
  }

  const bool merge = !body && !_pending.empty() && !_pending.back().body &&
                     _pending.back().own().size() + length <= mergeSize;

  if (merge) {
    _pending.back().append(chunks, length);
  } else {
    Pending pending;
    pending.append(chunks, length);
    pending.body = std::move(body);
    _pending.push_back(std::move(pending));
  }

  _bytes += total;
  return true;
}

std::size_t WriteQueue::fill(struct iovec* out, std::size_t max) const {
  std::size_t count  = 0;
  std::size_t offset = _offset;

  for (auto it = _pending.begin(); it != _pending.end() && count < max; ++it) {
    const std::string_view parts[] = {it->own(), it->body ? std::string_view(it->body->data) : std::string_view{}};

    for (auto part : parts) {
      // Skip what has already been sent of the first element.
      const auto skip = std::min(offset, part.size());
      part.remove_prefix(skip);
      offset -= skip;

      if (!part.empty() && count < max) {
        // iovec has no const variant. writev() does not modify the data.
        out[count].iov_base = const_cast<char*>(part.data());
        out[count].iov_len  = part.size();
        ++count;
      }
    }
  }

  return count;
}

void WriteQueue::consume(std::size_t n) {
  n = std::min(n, _bytes);
  _bytes -= n;

  while (n > 0) {
    const auto left = _pending.front().size() - _offset;

    if (n < left) {
      _offset += n;
      return;
    }

    n -= left;
    _offset = 0;
    _pending.pop_front();
  }
}

void WriteQueue::clear() {
  _pending.clear();
  _bytes  = 0;
  _offset = 0;
}

} // namespace eventhub
