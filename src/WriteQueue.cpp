#include "WriteQueue.hpp"

#include <algorithm>

namespace eventhub {

bool WriteQueue::push(std::initializer_list<std::string_view> chunks, SharedPayloadPtr body) {
  std::size_t length = 0;
  for (const auto chunk : chunks) {
    length += chunk.size();
  }

  const std::size_t total = length + (body ? body->data.size() : 0);
  if (total > _limit - _bytes) {
    return false;
  }

  if (total == 0) {
    return true;
  }

  const bool merge = !body && !_pending.empty() && !_pending.back().body &&
                     _pending.back().own.size() + length <= mergeSize;

  if (!merge) {
    _pending.emplace_back();
    _pending.back().own.reserve(length);
    _pending.back().body = std::move(body);
  }

  for (const auto chunk : chunks) {
    _pending.back().own.append(chunk);
  }

  _bytes += total;
  return true;
}

std::size_t WriteQueue::fill(struct iovec* out, std::size_t max) const {
  std::size_t count  = 0;
  std::size_t offset = _offset;

  for (auto it = _pending.begin(); it != _pending.end() && count < max; ++it) {
    const std::string_view parts[] = {it->own, it->body ? std::string_view(it->body->data) : std::string_view{}};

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
