#include <memory>
#include <random>
#include <string>
#include <vector>

#include "catch.hpp"
#include "WriteQueue.hpp"

namespace eventhub {
namespace {

// Everything unsent, gathered through fill() as a sender would see it.
std::string contents(const WriteQueue& queue, std::size_t areas = 4096) {
  std::vector<struct iovec> iov(areas);
  const auto count = queue.fill(iov.data(), iov.size());
  std::string out;

  for (std::size_t i = 0; i < count; ++i) {
    out.append(static_cast<const char*>(iov[i].iov_base), iov[i].iov_len);
  }
  return out;
}

SharedPayloadPtr shared(const std::string& data) {
  return std::make_shared<const SharedPayload>(data);
}

} // namespace

TEST_CASE("A write queue is consumed from any position", "[writequeue]") {
  const std::string head(10, 'h');  // Stored inline.
  const std::string owned(200, 'o'); // Too large to be stored inline.
  const std::string body(300, 'b');
  const auto expected = head + body + owned + body;

  // Stop at every byte, which covers the middle of head, owned and body.
  for (std::size_t sent = 0; sent <= expected.size(); ++sent) {
    WriteQueue queue(1 << 20);
    REQUIRE(queue.push({head}, shared(body)));
    REQUIRE(queue.push({owned}, shared(body)));

    queue.consume(sent);
    REQUIRE(queue.bytes() == expected.size() - sent);
    REQUIRE(queue.empty() == (sent == expected.size()));
    REQUIRE(contents(queue) == expected.substr(sent));
  }
}

TEST_CASE("A write queue rejects what would exceed its limit, and stays unchanged", "[writequeue]") {
  WriteQueue queue(100);

  REQUIRE(queue.push({std::string(40, 'a')}, shared(std::string(60, 'b'))));
  CHECK(queue.bytes() == 100); // Exactly at the limit.
  const auto before = contents(queue);

  CHECK_FALSE(queue.push({"x"}));
  CHECK_FALSE(queue.push({}, shared("x")));
  CHECK(contents(queue) == before);

  queue.consume(1);
  CHECK_FALSE(queue.push({"x"}, shared("y"))); // Only one byte too many.
  CHECK(queue.bytes() == 99);
  CHECK(queue.push({"x"}));

  queue.clear();
  CHECK(queue.empty());
  CHECK(contents(queue).empty());
  CHECK_FALSE(queue.push({std::string(101, 'a')}));
  CHECK(queue.empty());
}

TEST_CASE("A long prefix in front of a shared part is kept whole", "[writequeue]") {
  WriteQueue queue(1 << 20);
  const std::string prefix(5000, 'i'); // A client chosen request ID can be long.

  REQUIRE(queue.push({"header", prefix}, shared("body")));
  CHECK(contents(queue) == "header" + prefix + "body");
}

TEST_CASE("Small writes are merged, and fill() respects the number of areas", "[writequeue]") {
  WriteQueue queue(1 << 20);
  for (int i = 0; i < 1000; ++i) {
    REQUIRE(queue.push({"ab"}));
  }

  struct iovec iov[8];
  CHECK(queue.fill(iov, 8) == 1);
  CHECK(iov[0].iov_len == 2000);

  queue.clear();
  for (int i = 0; i < 10; ++i) {
    REQUIRE(queue.push({"p"}, shared("body")));
  }
  CHECK(queue.fill(iov, 8) == 8);
  CHECK(contents(queue, 3) == "pbodyp");
}

TEST_CASE("A write queue matches a plain string through random use", "[writequeue]") {
  std::mt19937 random(1234);
  const auto below = [&random](std::size_t n) { return static_cast<std::size_t>(random() % n); };
  const auto bytes = [&](std::size_t max) {
    std::string out(below(max + 1), '\0');
    for (auto& c : out) {
      c = static_cast<char>(random());
    }
    return out;
  };

  const std::size_t limit = 64 * 1024;
  WriteQueue queue(limit);
  std::string reference;

  for (int i = 0; i < 20000; ++i) {
    if (below(3) != 0) {
      // Sizes around both the inline and the merge threshold.
      const auto first  = bytes(below(4) == 0 ? 6000 : 40);
      const auto second = bytes(40);
      const auto body   = below(3) == 0 ? shared(bytes(500)) : nullptr;
      const auto added  = first + second + (body ? body->data : "");
      const bool fits   = reference.size() + added.size() <= limit;

      REQUIRE(queue.push({first, second}, body) == fits);
      if (fits) {
        reference += added;
      }
    } else {
      const auto n = below(reference.size() + 1);
      queue.consume(n);
      reference.erase(0, n);
    }

    REQUIRE(queue.bytes() == reference.size());
    // Comparing everything every time would be slow.
    if (i % 50 == 0) {
      REQUIRE(contents(queue) == reference);
    }
  }
  CHECK(contents(queue) == reference);
}

} // namespace eventhub
