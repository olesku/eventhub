#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <spdlog/logger.h>
#include <array>
#include <iterator>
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

namespace eventhub {
namespace {

// Largest write that is sent straight away, without going through the queue,
// when nothing else is waiting.
constexpr std::size_t unqueuedSendMax = 4096;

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
 * Queue several pieces of data as one write, and send what the socket takes.
 * Either all of them are queued or, if they don't fit, none and the connection
 * is shut down.
 * @param chunks Pieces to copy, in order.
 * @param body Shared data to send after the chunks, or nullptr.
 */
void Connection::write(std::initializer_list<std::string_view> chunks, SharedPayloadPtr body) {
  std::lock_guard<std::mutex> lock(_write_lock);

  if (isShutdown()) {
    return;
  }

  if (!_sendUnqueued(chunks, body)) {
    if (!_write_queue.push(chunks, std::move(body))) {
      _write_queue.clear();
      shutdown();
      LOG->error("Client {} exceeded max write buffer size of {}.", getIP(), NET_WRITE_BUFFER_MAX);
      return;
    }

    _flushLocked();
  }
}

/**
 * Send queued data. Called when we have an EPOLLOUT event.
 */
ssize_t Connection::flushSendBuffer() {
  std::lock_guard<std::mutex> lock(_write_lock);
  return _flushLocked();
}

/**
 * The common case is a small message to a client that keeps up. Gathering it on
 * the stack and writing it once costs less than queueing it: nothing is
 * allocated, and the reference count of a body shared between threads is left
 * alone.
 * @return false if the write has to go through the queue.
 */
bool Connection::_sendUnqueued(std::initializer_list<std::string_view> chunks, const SharedPayloadPtr& body) {
  std::size_t size = body ? body->data.size() : 0;
  for (const auto chunk : chunks) {
    size += chunk.size();
  }

  if (!_write_queue.empty() || size == 0 || size > unqueuedSendMax) {
    return false;
  }

  std::array<char, unqueuedSendMax> buffer;
  std::size_t length = 0;
  for (const auto chunk : chunks) {
    length += chunk.copy(buffer.data() + length, chunk.size());
  }
  if (body) {
    body->data.copy(buffer.data() + length, body->data.size());
  }

  const ssize_t sent = _transmit(buffer.data(), size);

  if (isShutdown()) {
    return true;
  }

  // Queue what the socket did not take. The queue is empty, so this cannot
  // fail. Queueing all of it and consuming the start keeps body shared, and
  // gives a TLS retry the same bytes.
  if (sent < static_cast<ssize_t>(size)) {
    _write_queue.push(chunks, body);
    _write_queue.consume(sent > 0 ? sent : 0);
  }

  _afterSend();
  return true;
}

ssize_t Connection::_flushLocked() {
  if (isShutdown()) {
    _disableEpollOut();
    return 0;
  }

  const ssize_t ret = _write_queue.empty() ? 0 : _send();

  if (!isShutdown()) {
    _afterSend();
  }

  return ret;
}

/**
 * Wait for the socket to become writable if anything is left to send, and
 * finish a pending shutdown if not.
 */
void Connection::_afterSend() {
  if (!_write_queue.empty()) {
    _enableEpollOut();
    return;
  }

  _disableEpollOut();

  if (_is_shutdown_after_flush) {
    shutdown();
  }
}

/**
 * Interpret the return value of write() or writev().
 * @return ret, 0 if nothing could be written right now, or -1 after shutting
 *         down because of an error.
 */
ssize_t Connection::_socketResult(ssize_t ret) {
  if (ret >= 0) {
    return ret;
  }

  if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
    return 0;
  }

  LOG->trace("Client {} write error: {}.", getIP(), strerror(errno));
  shutdown();
  return -1;
}

ssize_t Connection::_transmit(const char* data, std::size_t size) {
  return _socketResult(::write(_fd, data, size));
}

ssize_t Connection::_send() {
  // Well below IOV_MAX, and enough for many queued messages per system call.
  struct iovec iov[64];
  ssize_t sent = 0;

  while (!_write_queue.empty()) {
    const auto count  = _write_queue.fill(iov, std::size(iov));
    const ssize_t ret = _socketResult(::writev(_fd, iov, static_cast<int>(count)));

    if (ret <= 0) {
      return ret < 0 ? ret : sent;
    }

    _write_queue.consume(ret);
    sent += ret;
  }

  return sent;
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
  std::lock_guard<std::mutex> lock(_write_lock);

  if (_write_queue.empty()) {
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

  return count;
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
