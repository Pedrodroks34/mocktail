#include "window/frame_time_log.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <string>

namespace mocktail {
namespace window {
namespace {

TEST(FrameTimeLogTest, WritesInOrderAndCountsWhatDidNotFit) {
  char* text = nullptr;
  std::size_t size = 0;
  {
    // The writer empties the buffer once a second; the four records below
    // land well inside the first one.
    FrameTimeLog log(open_memstream(&text, &size), 2);
    log.Record("present", 1);
    log.Record("focus_lost", 2);
    log.Record("present", 3);
    log.Record("present", 4);
    log.Flush();
    log.Record("present", 5);
  }
  EXPECT_EQ(std::string(text, size),
            "monotonic_ns,event\n1,present\n2,focus_lost\ndropped,2\n"
            "5,present\n");
  std::free(text);
}

}  // namespace
}  // namespace window
}  // namespace mocktail
