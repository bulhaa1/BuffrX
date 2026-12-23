// The session watcher's grace rule and snapshot contract, without Windows audio. The live test
// (tests/audio_watch_live_tests.cpp) is what proves the events themselves.
#include <cstdint>
#include <cstdio>

#include "../src/engine/audio_watch.h"

namespace {

void expect(int& failures, bool ok, const char* what) {
  if (ok) return;
  std::printf("  FAIL %s\n", what);
  ++failures;
}

}  // namespace

int test_audio_watch_model() {
  std::printf("audio session watcher model\n");
  int failures = 0;

  // An active session is visible no matter how old its last change is.
  expect(failures, bx::watched_session_visible(true, 0, 100000, 1500), "an active session is always visible");

  // An inactive one is visible inside the grace window and hidden after it.
  expect(failures, bx::watched_session_visible(false, 1000, 1000, 1500), "the moment it goes inactive it is visible");
  expect(failures, bx::watched_session_visible(false, 1000, 2000, 1500), "it is visible 1s into a 1.5s grace");
  expect(failures, bx::watched_session_visible(false, 1000, 2500, 1500), "the grace boundary is inclusive");
  expect(failures, !bx::watched_session_visible(false, 1000, 2501, 1500), "one millisecond past the grace it is hidden");
  expect(failures, !bx::watched_session_visible(false, 1000, 60000, 1500), "and stays hidden");

  // A zero grace keeps only active sessions.
  expect(failures, !bx::watched_session_visible(false, 1000, 1001, 0), "zero grace hides an inactive session at once");

  // GetTickCount64 is 64-bit but a clock that stepped back must not hide every session.
  expect(failures, bx::watched_session_visible(false, 5000, 4000, 1500), "a change time in the future stays visible");
  expect(failures, bx::watched_session_visible(false, 0, 0, 0), "an unchanged timestamp is visible");

  expect(failures, !bx::watched_session_remove(false, 1000, false),
         "a long inactive session keeps its event subscription");
  expect(failures, bx::watched_session_remove(false, 0, false), "an expired session is removed");
  expect(failures, bx::watched_session_remove(true, 1000, true), "an exited process is removed");
  expect(failures, bx::watched_repair_due(30000, 30000), "repair runs at its first deadline");
  expect(failures, !bx::watched_repair_due(29999, 30000), "repair waits for its deadline");

  // One loud sample opens a span; closing it yields [t, t + one sample period] exactly once.
  {
    bx::AudibleTracker tracker;
    tracker.feed("one", 42, "app.exe", false, 0.5f, 1000);
    tracker.feed("one", 42, "app.exe", false, 0.0f, 1800);
    const std::vector<bx::AudibleSpan> closed = tracker.take(1800);
    expect(failures, closed.size() == 1 && closed[0].key == "one" && closed[0].pid == 42 &&
                         closed[0].exe == "app.exe" && !closed[0].system_sounds && closed[0].start_ms == 1000 &&
                         closed[0].end_ms == 1250,
           "one loud sample gives a span from the sample to one sample period later");
    expect(failures, tracker.take(1800).empty(), "a closed span is returned only once");
  }

  // Continuous loud samples stay one span.
  {
    bx::AudibleTracker tracker;
    for (uint64_t now = 1000; now <= 2000; now += 250) tracker.feed("run", 7, "game.exe", false, 0.3f, now);
    tracker.feed("run", 7, "game.exe", false, 0.0f, 3000);
    const std::vector<bx::AudibleSpan> closed = tracker.take(3000);
    expect(failures, closed.size() == 1 && closed[0].start_ms == 1000 && closed[0].end_ms == 2250,
           "continuous loud samples give one span");
  }

  // A 500 ms silence keeps one span; a 1000 ms silence splits it into two.
  {
    bx::AudibleTracker kept;
    kept.feed("gap", 1, "a.exe", false, 0.4f, 1000);
    kept.feed("gap", 1, "a.exe", false, 0.0f, 1250);
    kept.feed("gap", 1, "a.exe", false, 0.4f, 1500);
    kept.feed("gap", 1, "a.exe", false, 0.0f, 2500);
    const std::vector<bx::AudibleSpan> one = kept.take(2500);
    expect(failures, one.size() == 1 && one[0].start_ms == 1000 && one[0].end_ms == 1750,
           "a 500 ms silence keeps one span");

    bx::AudibleTracker split;
    split.feed("gap", 1, "a.exe", false, 0.4f, 1000);
    split.feed("gap", 1, "a.exe", false, 0.0f, 1250);
    split.feed("gap", 1, "a.exe", false, 0.0f, 1500);
    split.feed("gap", 1, "a.exe", false, 0.4f, 2000);
    split.feed("gap", 1, "a.exe", false, 0.0f, 3000);
    const std::vector<bx::AudibleSpan> two = split.take(3000);
    expect(failures, two.size() == 2 && two[0].start_ms == 1000 && two[0].end_ms == 1250 &&
                         two[1].start_ms == 2000 && two[1].end_ms == 2250,
           "a 1000 ms silence splits into two spans");
  }

  // take() reports an open span as [start, now] again and again until it closes.
  {
    bx::AudibleTracker tracker;
    tracker.feed("open", 9, "b.exe", false, 0.5f, 1000);
    const std::vector<bx::AudibleSpan> first = tracker.take(1300);
    expect(failures, first.size() == 1 && first[0].start_ms == 1000 && first[0].end_ms == 1300,
           "an open span is reported as [start, now]");
    const std::vector<bx::AudibleSpan> second = tracker.take(1600);
    expect(failures, second.size() == 1 && second[0].start_ms == 1000 && second[0].end_ms == 1600,
           "the same open span is reported again, extended to the new now");
    tracker.feed("open", 9, "b.exe", false, 0.0f, 1800);
    const std::vector<bx::AudibleSpan> closed = tracker.take(1800);
    expect(failures, closed.size() == 1 && closed[0].start_ms == 1000 && closed[0].end_ms == 1250,
           "the open span closes at its last audible sample plus one period");
    expect(failures, tracker.take(1900).empty(), "and is not reported after its closing take");
  }

  // forget() closes and keeps the open span for the next take.
  {
    bx::AudibleTracker tracker;
    tracker.feed("gone", 3, "c.exe", false, 0.5f, 1000);
    tracker.feed("gone", 3, "c.exe", false, 0.5f, 1250);
    tracker.forget("gone");
    const std::vector<bx::AudibleSpan> closed = tracker.take(2000);
    expect(failures, closed.size() == 1 && closed[0].start_ms == 1000 && closed[0].end_ms == 1500,
           "forget closes an open span at its last audible sample plus one period");
    expect(failures, tracker.take(2000).empty(), "the forgotten span is returned only once");
  }

  // Quiet samples never open a span.
  {
    bx::AudibleTracker tracker;
    tracker.feed("quiet", 4, "d.exe", false, 0.0f, 1000);
    tracker.feed("quiet", 4, "d.exe", false, 0.0009f, 1250);
    tracker.feed("quiet", 4, "d.exe", false, 0.0009f, 1500);
    expect(failures, tracker.take(1500).empty(), "quiet samples never open a span");
  }

  return failures;
}
