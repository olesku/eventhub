#pragma once

#include <netinet/in.h>
#include <stdint.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <ctime>
#include <functional>
#include <initializer_list>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Forward.hpp"
#include "Common.hpp"
#include "WriteQueue.hpp"
#include "EventhubBase.hpp"
#include "http/Types.hpp"
#include "jsonrpc/jsonrpcpp.hpp"
#include "websocket/Types.hpp"

namespace eventhub {
using ConnectionPtr          = std::shared_ptr<Connection>;
using ConnectionWeakPtr      = std::weak_ptr<Connection>;
using ConnectionListIterator = std::list<ConnectionPtr>::iterator;

enum class ConnectionState {
  HTTP,
  WEBSOCKET,
  SSE
};

struct TopicSubscription {
  std::shared_ptr<Topic> topic;
  std::list<std::pair<ConnectionWeakPtr, jsonrpcpp::Id>>::iterator topicListIterator;
  jsonrpcpp::Id rpcSubscriptionRequestId;
};

struct ConnectionCallbacks {
  // Callbacks run synchronously while the connection is alive. References to
  // the connection, request and payload are valid only for the callback call.
  std::function<void(Connection&, const http::Request&)> onHttpRequest;
  std::function<void(Connection&, http::ParseError)> onHttpError;
  std::function<void(Connection&, websocket::FrameType, const std::string&)> onWebSocketMessage;
  std::function<void(Connection&, websocket::ParserError)> onWebSocketError;
};

class Connection : public EventhubBase, public std::enable_shared_from_this<Connection> {
public:
  Connection(int fd, struct sockaddr_in* csin, Worker* worker, Config& cfg, ConnectionCallbacks callbacks);
  virtual ~Connection();

  void write(const std::string& data);
  // The chunks are copied. body is sent after them and only referred to.
  void write(std::initializer_list<std::string_view> chunks, SharedPayloadPtr body = nullptr);
  virtual void read();
  ssize_t flushSendBuffer();

  int addToEpoll(uint32_t epollEvents);
  int removeFromEpoll();

  ConnectionState setState(ConnectionState newState);
  ConnectionState getState();
  void enableWebSocketCompression();
  bool hasWebSocketCompression() const { return _websocket_compression; }
  void countWebSocketSent(std::size_t wireBytes, std::size_t uncompressedBytes);
  void countInflationLimitRejected();
  AccessController* getAccessController();
  void assignConnectionListIterator(std::list<ConnectionPtr>::iterator connectionIterator);
  ConnectionListIterator getConnectionListIterator();
  ConnectionPtr getSharedPtr();
  const std::string getIP();

  void subscribe(const std::string& topicPattern, const jsonrpcpp::Id subscriptionRequestId);
  bool unsubscribe(const std::string& topicPattern);
  std::size_t unsubscribeAll();
  std::vector<std::string> listSubscriptions();

  void shutdownAfterFlush();
  void shutdown();
  bool isShutdown() { return _is_shutdown; }

protected:
  int _fd;
  struct sockaddr_in _csin;
  Worker* _worker;
  struct epoll_event _epoll_event{};
  WriteQueue _write_queue{NET_WRITE_BUFFER_MAX};
  std::vector<char> _read_buffer;
  std::mutex _write_lock;
  std::mutex _subscription_list_lock;
  std::unique_ptr<AccessController> _access_controller;
  ConnectionState _state = ConnectionState::HTTP;
  bool _is_shutdown;
  bool _is_shutdown_after_flush;
  std::list<std::shared_ptr<Connection>>::iterator _connection_list_iterator;
  std::unordered_map<std::string, TopicSubscription> _subscribedTopics;

  void _enableEpollOut();
  void _disableEpollOut();
  // The two below are how a subclass changes the way bytes get to the client.
  // Both are called with _write_lock held and shut down on a fatal error.

  // Write once. Returns the number of bytes taken, 0 if the socket is full, or
  // a negative value after an error.
  virtual ssize_t _transmit(const char* data, std::size_t size);
  // Send as much of _write_queue as the socket takes, consuming what was sent.
  virtual ssize_t _send();
  void _parseRequest(std::size_t bytesRead);
  void _countState(ConnectionState state, bool entering);

private:
  ssize_t _flushLocked();
  bool _sendUnqueued(std::initializer_list<std::string_view> chunks, const SharedPayloadPtr& body);
  void _afterSend();
  ssize_t _socketResult(ssize_t ret);

  bool _websocket_compression = false;
  ConnectionCallbacks _callbacks;
  std::unique_ptr<http::Parser> _http_parser;
  std::unique_ptr<websocket::Parser> _websocket_parser;
};

} // namespace eventhub
