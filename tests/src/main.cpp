#include <signal.h>

#define CATCH_CONFIG_RUNNER
#include "catch.hpp"

int main(int argc, char* argv[]) {
  // As the server does. A write to a socket the peer has closed must return an
  // error rather than end the test run.
  signal(SIGPIPE, SIG_IGN);

  return Catch::Session().run(argc, argv);
}
