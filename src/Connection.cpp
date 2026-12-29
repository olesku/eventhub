#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <spdlog/logger.h>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Forward.hpp"
#include "Connection.hpp"
#include "Common.hpp"
#include "ConnectionWorker.hpp"
#include "Topic.hpp"
#include "TopicManager.hpp"
#include "http/Parser.hpp"
#include "websocket/Parser.hpp"
#include "AccessController.hpp"
#include "Logger.hpp"
#include "Util.hpp"

namespace eventhub {
namespace {
// Event IDs are derived from the publish timestamp, which a publisher may set
// itself, so two different events can share an ID. Compare the content too.
std::size_t eventFingerprint(const nlohmann::json& event) {
  const auto hashField = [&event](const char* name) {
    const auto it = event.find(name);
    if (it == event.end()) {
      return std::size_t{0};
    }
    if (it->is_string()) {
      return std::hash<std::string_view>{}(it->get_ref<const std::string&>());
    }
    return std::hash<std::string>{}(it->dump());
  };

  const auto topic = hashField("topic");
  return topic ^ (hashField("message") + 0x9e3779b97f4a7c15ULL + (topic << 6) + (topic >> 2));
}

const std::string* eventId(const nlohmann::json& event) {
  const auto it = event.find("id");
  if (it == event.end() || !it->is_string()) {
    return nullptr;
  }
  return &it->get_ref<const std::string&>();
}
} // namespace

Connection::Connection(int fd, struct sockaddr_in* csin, Worker* worker, Config& cfg,
                       ConnectionCallbacks callbacks) :
  EventhubBase(cfg), _fd(fd), _worker(worker), _callbacks(std::move(callbacks)) {

  _is_shutdown             = false;
  _is_shutdown_after_flush = false;

  memcpy(&_csin, csin, sizeof(struct sockaddr_in));
  int flag = 1;

  // Set socket to non-blocking.
  fcntl(fd, F_SETFL, O_NONBLOCK);

  // Set KEEPALIVE on socket.
  setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<char*>(&flag), sizeof(int));

// If we have TCP_USER_TIMEOUT set it to 10 seconds.
#ifdef TCP_USER_TIMEOUT
  int timeout = 10000;
  setsockopt(fd, SOL_TCP, TCP_USER_TIMEOUT, reinterpret_cast<char*>(&timeout), sizeof(timeout));
#endif

  // Set TCP_NODELAY on socket.
  setsockopt(_fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char*>(&flag), sizeof(int));

  LOG->trace("Client {} connected.", getIP());

  http::ParserCallbacks httpCallbacks;
  httpCallbacks.onRequest = [this](const http::Request& request) {
    if (_callbacks.onHttpRequest) {
      _callbacks.onHttpRequest(*this, request);
    }
  };
  httpCallbacks.onError = [this](http::ParseError error) {
    if (_callbacks.onHttpError) {
      _callbacks.onHttpError(*this, error);
    }
  };
  _http_parser = std::make_unique<http::Parser>(std::move(httpCallbacks));

  websocket::ParserCallbacks websocketCallbacks;
  websocketCallbacks.onMessage = [this](websocket::FrameType frameType, const std::string& data) {
    // Control frames are never compressed and carry no application data.
    if (_worker && (frameType == websocket::FrameType::TEXT_FRAME || frameType == websocket::FrameType::BINARY_FRAME)) {
      _worker->getMetrics().websocket_received_bytes += _websocket_parser->messageWireSize();
      _worker->getMetrics().websocket_received_uncompressed_bytes += data.size();
    }

    if (_callbacks.onWebSocketMessage) {
      _callbacks.onWebSocketMessage(*this, frameType, data);
    }
  };
  websocketCallbacks.onError = [this](websocket::ParserError error) {
    if (_callbacks.onWebSocketError) {
      _callbacks.onWebSocketError(*this, error);
    }
  };
  _websocket_parser = std::make_unique<websocket::Parser>(MAX_DATA_FRAME_SIZE, std::move(websocketCallbacks));
  _access_controller = std::make_unique<AccessController>(cfg);

  // Set initial state.
  setState(ConnectionState::HTTP);

  _read_buffer.resize(NET_READ_BUFFER_SIZE);
}

Connection::~Connection() {
  LOG->trace("Client {} disconnected.", getIP());

  if (_websocket_compression && _worker) {
    _worker->getMetrics().compression_connections_count--;
  }

  _countState(_state, false);

  close(_fd);
  unsubscribeAll();
}

/**
 * Add EPOLLOUT to the list of monitored events for this client.
 */
void Connection::_enableEpollOut() {
  if (_worker->getEpollFileDescriptor() != -1 && !(_epoll_event.events & EPOLLOUT)) {
    _epoll_event.events |= EPOLLOUT;
    epoll_ctl(_worker->getEpollFileDescriptor(), EPOLL_CTL_MOD, _fd, &_epoll_event);
  }
}

/**
 * Remove EPOLLOUT from the list of monitored events for this client.
 */
void Connection::_disableEpollOut() {
  if (_worker->getEpollFileDescriptor() != -1 && (_epoll_event.events & EPOLLOUT)) {
    _epoll_event.events &= ~EPOLLOUT;
    epoll_ctl(_worker->getEpollFileDescriptor(), EPOLL_CTL_MOD, _fd, &_epoll_event);
  }
}

/**
 * Remove n bytes from the beginning og the write buffer.
 */
std::size_t Connection::_pruneWriteBuffer(std::size_t bytes) {
  if (_write_buffer.length() < 1) {
    return 0;
  }

  if (bytes >= _write_buffer.length()) {
    _write_buffer.clear();
    return 0;
  }

  _write_buffer = _write_buffer.substr(bytes, std::string::npos);
  return _write_buffer.length();
}

/**
 * Read from client, parse and call the correct handler.
 */
void Connection::read() {
  if (isShutdown()) {
    return;
  }

  // Keep the backing storage intact so _read_buffer.data() never dangles; we
  // previously cleared the vector here, which left ::read() writing through a
  // null pointer on some STL implementations.
  ssize_t bytesRead = ::read(_fd, _read_buffer.data(), _read_buffer.size());

  if (bytesRead <= 0) {
    if (errno != EAGAIN) {
      shutdown();
    }

    return;
  }

  _parseRequest(bytesRead);
}

/**
 * Parse the request present in our read buffer and call the correct handler.
 */
void Connection::_parseRequest(std::size_t bytesRead) {
  // Redirect request to either HTTP handler or websocket handler
  // based on which state the client is in.
  switch (getState()) {
    case ConnectionState::HTTP:
      _http_parser->parse(_read_buffer.data(), bytesRead);
      // A request callback may upgrade the protocol. Keep the parser alive
      // until that callback and parse() have both returned.
      if (getState() != ConnectionState::HTTP) {
        _http_parser.reset();
      }
      break;

    case ConnectionState::WEBSOCKET:
      _websocket_parser->parse(std::string_view(_read_buffer.data(), bytesRead));
      break;

    default:
      LOG->debug("Connection {} has invalid state, disconnecting.", getIP());
      shutdown();
  }
}

/**
 * Add data to send buffer and enable EPOLLOUT on the socket.
 */
void Connection::write(const std::string& data) {
  write(std::initializer_list<std::string_view>{data});
}

/**
 * Add several pieces of data to the send buffer as one write.
 * Either all of them are added or, if they don't fit, none and the connection
 * is shut down.
 * @param chunks Pieces to append, in order.
 */
void Connection::write(std::initializer_list<std::string_view> chunks) {
  std::lock_guard<std::mutex> lock(_write_lock);

  if (isShutdown()) {
    return;
  }

  // Check that everything fits before touching the buffer. Subtracting
  // avoids overflowing the sum.
  auto size = _write_buffer.size();
  for (const auto chunk : chunks) {
    if (chunk.size() > NET_WRITE_BUFFER_MAX - size) {
      _write_buffer.clear();
      shutdown();
      LOG->error("Client {} exceeded max write buffer size of {}.", getIP(), NET_WRITE_BUFFER_MAX);
      return;
    }
    size += chunk.size();
  }

  if (size > _write_buffer.capacity()) {
    _write_buffer.reserve(size);
  }

  for (const auto chunk : chunks) {
    if (!chunk.empty()) {
      _write_buffer.append(chunk);
    }
  }

  if (!_write_buffer.empty()) {
    flushSendBuffer();
  }
}

/**
 * Write send buffer to the client.
 * This function is only called when we have an EPOLLOUT event.
 **/
ssize_t Connection::flushSendBuffer() {
  if (_write_buffer.empty() || isShutdown()) {
    _disableEpollOut();
    return 0;
  }

  ssize_t ret = ::write(_fd, _write_buffer.c_str(), _write_buffer.length());

  if (ret <= 0) {
    if (errno != EAGAIN && errno != EWOULDBLOCK) {
      LOG->trace("Client {} write error: {}.", getIP(), strerror(errno));
      shutdown();
    } else {
      _enableEpollOut();
    }
  } else if ((std::size_t)ret < _write_buffer.length()) {
    LOG->trace("Client {} could not write() entire buffer, wrote {} of {} bytes.", getIP(), ret, _write_buffer.length());
    _pruneWriteBuffer(ret);
    _enableEpollOut();
  } else {
    _disableEpollOut();
    _write_buffer.clear();
  }

  if (_write_buffer.empty() && _is_shutdown_after_flush) {
    shutdown();
  }

  return ret;
}

/**
 * Shut down the connection.
 */
void Connection::shutdown() {
  if (!_is_shutdown) {
    ::shutdown(_fd, SHUT_RDWR);
    _is_shutdown = true;
  }
}

/**
 * Shut down the client after all data in our send buffer is succesfully
 * written to the client.
 */
void Connection::shutdownAfterFlush() {
  if (_write_buffer.empty()) {
    shutdown();
    return;
  }

  _is_shutdown_after_flush = true;
}

const std::string Connection::getIP() {
  char ip[32];
  inet_ntop(AF_INET, &_csin.sin_addr, reinterpret_cast<char*>(&ip), 32);

  return ip;
}

int Connection::addToEpoll(uint32_t epollEvents) {
  _epoll_event.events   = epollEvents;
  _epoll_event.data.fd  = _fd;
  _epoll_event.data.ptr = static_cast<void*>(this);

  int ret = epoll_ctl(_worker->getEpollFileDescriptor(), EPOLL_CTL_ADD, _fd, &_epoll_event);

  return ret;
}

int Connection::removeFromEpoll() {
  if (_worker->getEpollFileDescriptor() != -1) {
    return epoll_ctl(_worker->getEpollFileDescriptor(), EPOLL_CTL_DEL, _fd, 0);
  }

  return 0;
}

ConnectionState Connection::setState(ConnectionState newState) {
  if (newState != _state) {
    _countState(_state, false);
    _countState(newState, true);
  }

  _state = newState;
  return newState;
}

/**
 * Keep the per-protocol connection gauges in step with this connection.
 * @param state State the connection enters or leaves.
 * @param entering True when entering the state, false when leaving it.
 */
void Connection::_countState(ConnectionState state, bool entering) {
  if (!_worker) {
    return;
  }

  auto& metrics = _worker->getMetrics();
  if (state == ConnectionState::WEBSOCKET) {
    entering ? metrics.websocket_connections_count++ : metrics.websocket_connections_count--;
  } else if (state == ConnectionState::SSE) {
    entering ? metrics.sse_connections_count++ : metrics.sse_connections_count--;
  }
}

void Connection::subscribe(const std::string& topicPattern, const jsonrpcpp::Id subscriptionRequestId) {
  std::lock_guard<std::mutex> lock(_subscription_list_lock);
  auto tm = _worker->getTopicManager();

  if (_subscribedTopics.count(topicPattern)) {
    return;
  }

  auto topicSubscription = tm->subscribeConnection(getSharedPtr(), topicPattern, subscriptionRequestId);
  _subscribedTopics.insert(std::make_pair(topicPattern, TopicSubscription{topicSubscription.first, topicSubscription.second, subscriptionRequestId}));
}

ConnectionState Connection::getState() {
  return _state;
}

void Connection::enableWebSocketCompression() {
  _websocket_parser->enableCompression();

  if (!_websocket_compression && _worker) {
    _worker->getMetrics().compression_connections_count++;
  }
  _websocket_compression = true;
}

/**
 * Account for a WebSocket message sent to this client.
 * @param wireBytes Size of the payload as sent.
 * @param uncompressedBytes Size of the same payload without compression.
 */
void Connection::countWebSocketSent(std::size_t wireBytes, std::size_t uncompressedBytes) {
  if (_worker) {
    _worker->getMetrics().websocket_sent_bytes += wireBytes;
    _worker->getMetrics().websocket_sent_uncompressed_bytes += uncompressedBytes;
  }
}

/**
 * Account for a message from this client that was refused by the inflation limit.
 */
void Connection::countInflationLimitRejected() {
  if (_worker) {
    _worker->getMetrics().inflation_limit_rejected_count++;
  }
}

AccessController* Connection::getAccessController() {
  return _access_controller.get();
}

void Connection::assignConnectionListIterator(std::list<ConnectionPtr>::iterator connectionIterator) {
  _connection_list_iterator = connectionIterator;
}

ConnectionListIterator Connection::getConnectionListIterator() {
  return _connection_list_iterator;
}

ConnectionPtr Connection::getSharedPtr() {
  return shared_from_this();
}

bool Connection::unsubscribe(const std::string& topicPattern) {
  std::lock_guard<std::mutex> lock(_subscription_list_lock);
  auto tm = _worker->getTopicManager();

  if (_subscribedTopics.count(topicPattern) == 0) {
    return false;
  }

  auto it            = _subscribedTopics.find(topicPattern);
  auto& subscription = it->second;

  subscription.topic->deleteSubscriberByIterator(subscription.topicListIterator);

  if (subscription.topic->getSubscriberCount() == 0) {
    tm->deleteTopic(topicPattern);
  }

  _subscribedTopics.erase(it);
  _forgetReplayedEvents(topicPattern);

  return true;
}

std::size_t Connection::unsubscribeAll() {
  std::lock_guard<std::mutex> lock(_subscription_list_lock);
  auto tm    = _worker->getTopicManager();
  auto count = _subscribedTopics.size();

  for (auto it = _subscribedTopics.begin(); it != _subscribedTopics.end();) {
    auto& subscription = it->second;
    subscription.topic->deleteSubscriberByIterator(subscription.topicListIterator);

    if (subscription.topic->getSubscriberCount() == 0) {
      tm->deleteTopic(it->first);
    }

    it = _subscribedTopics.erase(it);
  }

  {
    std::lock_guard<std::mutex> replayLock(_replayed_events_lock);
    _replayed_events.clear();
    _replayed_event_count.store(0, std::memory_order_relaxed);
  }

  return count;
}

/**
 * Remember an event that was sent to this client from the cache.
 * @param topicPattern Topic or filter of the subscription it was replayed for.
 * @param event Event with at least an "id".
 */
void Connection::rememberReplayedEvent(const std::string& topicPattern, const nlohmann::json& event) {
  const auto* id = eventId(event);
  if (!id) {
    return;
  }

  std::lock_guard<std::mutex> lock(_replayed_events_lock);
  auto& replayed = _replayed_events[topicPattern];

  if (replayed.events.emplace(*id, eventFingerprint(event)).second) {
    _replayed_event_count.fetch_add(1, std::memory_order_relaxed);
  }
  replayed.expireAt = Util::getTimeSinceEpoch() + REPLAY_DEDUP_WINDOW_MS;
}

/**
 * Check if a live event was already sent to this client from the cache.
 * A match is forgotten, so only one live copy is dropped per replayed event.
 * @param topicPattern Topic or filter of the subscription the event matched.
 * @param event Live event.
 * @return true if the event must not be delivered again.
 */
bool Connection::consumeReplayedEvent(const std::string& topicPattern, const nlohmann::json& event) {
  std::lock_guard<std::mutex> lock(_replayed_events_lock);
  const auto it = _replayed_events.find(topicPattern);
  if (it == _replayed_events.end()) {
    return false;
  }

  auto& replayed = it->second;
  if (Util::getTimeSinceEpoch() > replayed.expireAt) {
    _replayed_event_count.fetch_sub(replayed.events.size(), std::memory_order_relaxed);
    _replayed_events.erase(it);
    return false;
  }

  const auto* id = eventId(event);
  if (!id) {
    return false;
  }

  const auto match = replayed.events.find(*id);
  if (match == replayed.events.end() || match->second != eventFingerprint(event)) {
    return false;
  }

  replayed.events.erase(match);
  _replayed_event_count.fetch_sub(1, std::memory_order_relaxed);
  if (replayed.events.empty()) {
    _replayed_events.erase(it);
  }

  return true;
}

void Connection::_forgetReplayedEvents(const std::string& topicPattern) {
  std::lock_guard<std::mutex> lock(_replayed_events_lock);
  const auto it = _replayed_events.find(topicPattern);
  if (it == _replayed_events.end()) {
    return;
  }

  _replayed_event_count.fetch_sub(it->second.events.size(), std::memory_order_relaxed);
  _replayed_events.erase(it);
}

std::vector<std::string> Connection::listSubscriptions() {
  std::lock_guard<std::mutex> lock(_subscription_list_lock);
  std::vector<std::string> subscriptionList;

  for (auto& topic : _subscribedTopics) {
    subscriptionList.push_back(topic.first);
  }

  return subscriptionList;
}

} // namespace eventhub
