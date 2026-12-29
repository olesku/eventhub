#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>

#include "Logger.hpp"

// How many events to maximum read in one call to epoll_wait.
static constexpr unsigned int MAXEVENTS = 1024;

// Read buffer size.
static constexpr std::size_t NET_READ_BUFFER_SIZE = 512;

// Maximum size of a complete WebSocket data message, including all fragments.
static constexpr std::size_t MAX_DATA_FRAME_SIZE = (1024 * 1000) * 8;

// Max write buffer size. An event is slightly larger than the publish request
// it came from, since an event ID and the publisher's origin are added. Without
// the headroom, a publish close to the message limit would disconnect every
// subscriber.
static constexpr std::size_t NET_WRITE_BUFFER_MAX = MAX_DATA_FRAME_SIZE + 64 * 1024;

// String used in Sec-WebSocket-Accept header during websocket handshake.
static constexpr const char* WS_MAGIC_STRING = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11\0";

// Delay metric sample rate.
static constexpr unsigned int METRIC_DELAY_SAMPLE_RATE_MS = 5000;

// How long events replayed from the cache are remembered per subscription, so
// that a live copy of the same event that is still in flight can be dropped.
// The live copy normally trails the cache by milliseconds.
static constexpr int64_t REPLAY_DEDUP_WINDOW_MS = 10 * 1000;

// Cache purger interval.
static constexpr unsigned int CACHE_PURGER_INTERVAL_MS = (60 * 1000);

// Maximum SSL handshake retries.
static const unsigned int SSL_MAX_HANDSHAKE_RETRY = 5;
