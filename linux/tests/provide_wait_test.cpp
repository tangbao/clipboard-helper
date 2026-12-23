// provide_wait tests — what ends a paste that waits for PROVIDE_DATA. All
// three backends run this code; the Wayland ones cannot be started here.

#include "provide_wait.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "test_lite.h"

using namespace leviathan::clipboard_helper;
using std::chrono::milliseconds;

namespace {

struct State {
    std::mutex                               mu;
    std::condition_variable                  cv;
    std::atomic<bool>                        stop{false};
    std::string                              current_hash{"h"};
    std::optional<std::vector<std::uint8_t>> pending_data;
    std::string                              pending_data_hash;
    DataRequests                             requests;
};

int AsInt(ProvideOutcome o) { return static_cast<int>(o); }

// Waits for "h" while another thread applies `event`. The limit is far above
// anything a woken waiter needs; reaching it is a Timeout, not a hang.
ProvideOutcome WaitWhile(State& s, const std::function<void(State&)>& event) {
    std::unique_lock<std::mutex> lock(s.mu);
    const auto                   ticket = s.requests.Sent("h");
    std::thread                  other([&] {
        std::this_thread::sleep_for(milliseconds(30));
        {
            std::lock_guard<std::mutex> g(s.mu);
            event(s);
        }
        s.cv.notify_all();
    });
    const auto outcome = WaitForProvidedData(s, lock, "h", ticket, milliseconds(5000));
    lock.unlock();
    other.join();
    return outcome;
}

}  // namespace

TEST(ProvideWait, DataEndsTheWait) {
    State s;
    EXPECT_EQ(AsInt(WaitWhile(s, [](State& st) { AcceptProvidedData(st, "h", {1, 2}); })),
              AsInt(ProvideOutcome::Data));
    EXPECT_EQ(*s.pending_data, (std::vector<std::uint8_t>{1, 2}));
}

TEST(ProvideWait, ReplacedAnnouncementEndsTheWait) {
    State s;
    EXPECT_EQ(AsInt(WaitWhile(s, [](State& st) { st.current_hash = "newer"; })),
              AsInt(ProvideOutcome::Stale));
}

TEST(ProvideWait, AnswerForAnotherAnnouncementIsDropped) {
    State s;
    EXPECT_FALSE(AcceptProvidedData(s, "old", {1}));
    EXPECT_FALSE(s.pending_data.has_value());
}

TEST(ProvideWait, ErrorEndsTheOnlyWait) {
    State s;
    EXPECT_EQ(AsInt(WaitWhile(s, [](State& st) { st.requests.AnsweredWithError(); })),
              AsInt(ProvideOutcome::Failed));
}

TEST(ProvideWait, StopEndsTheWait) {
    State s;
    EXPECT_EQ(AsInt(WaitWhile(s, [](State& st) { st.stop = true; })),
              AsInt(ProvideOutcome::Stopping));
}

TEST(ProvideWait, EmptyAnswerEndsTheWaitAndIsNotKept) {
    State s;
    EXPECT_EQ(AsInt(WaitWhile(s, [](State& st) { AcceptProvidedData(st, "h", {}); })),
              AsInt(ProvideOutcome::Failed));
    EXPECT_FALSE(s.pending_data.has_value());
    // The next paste waits for an answer of its own.
    EXPECT_EQ(AsInt(WaitWhile(s, [](State& st) { AcceptProvidedData(st, "h", {7}); })),
              AsInt(ProvideOutcome::Data));
}

TEST(ProvideWait, EmptyAnswerKeepsDataThatAlreadyArrived) {
    State s;
    AcceptProvidedData(s, "h", {1});
    AcceptProvidedData(s, "h", {});
    ASSERT_TRUE(s.pending_data.has_value());
    EXPECT_EQ(s.pending_data->size(), static_cast<std::size_t>(1));
}

TEST(ProvideWait, AnswerBeforeTheWaitStartsCounts) {
    State                        s;
    std::unique_lock<std::mutex> lock(s.mu);
    const auto                   ticket = s.requests.Sent("h");
    AcceptProvidedData(s, "h", {});
    EXPECT_EQ(AsInt(WaitForProvidedData(s, lock, "h", ticket, milliseconds(5000))),
              AsInt(ProvideOutcome::Failed));
}

TEST(ProvideWait, SilenceTimesOut) {
    State                        s;
    std::unique_lock<std::mutex> lock(s.mu);
    EXPECT_EQ(AsInt(WaitForProvidedData(s, lock, "h", s.requests.Sent("h"), milliseconds(20))),
              AsInt(ProvideOutcome::Timeout));
}

// ─── Which request a failure belongs to ──────────────────────────────────

TEST(DataRequests, LateEmptyAnswerDoesNotFailTheNextRequest) {
    DataRequests r;
    const auto   first = r.Sent("h");
    r.Done(first);  // gave up waiting
    const auto second = r.Sent("h");
    r.AnsweredEmpty("h");
    EXPECT_FALSE(r.Failed(second));
    r.AnsweredEmpty("h");
    EXPECT_TRUE(r.Failed(second));
}

TEST(DataRequests, LateErrorDoesNotFailAnUnrelatedRequest) {
    DataRequests r;
    r.Done(r.Sent("old"));
    const auto current = r.Sent("new");
    r.AnsweredWithError();  // from either one
    EXPECT_FALSE(r.Failed(current));
    // The old one turns out to be answered, so the error was the new one's.
    r.AnsweredEmpty("old");
    EXPECT_TRUE(r.Failed(current));
}

TEST(DataRequests, DataForTheOtherRequestSettlesAnEarlierError) {
    DataRequests r;
    r.Done(r.Sent("old"));
    const auto current = r.Sent("new");
    r.AnsweredWithError();
    r.AnsweredWithData("old");
    EXPECT_TRUE(r.Failed(current));
}

TEST(DataRequests, AllTargetsOfAPasteFailOnceAllAreAnswered) {
    DataRequests r;
    const auto   a = r.Sent("h"), b = r.Sent("h");
    r.AnsweredWithError();
    EXPECT_FALSE(r.Failed(a) || r.Failed(b));
    r.AnsweredWithError();
    EXPECT_TRUE(r.Failed(a) && r.Failed(b));
}

TEST(DataRequests, UnaskedFailuresAreNotHeldAgainstTheNextRequest) {
    DataRequests r;
    r.AnsweredWithError();
    r.AnsweredEmpty("h");
    const auto t = r.Sent("h");
    EXPECT_FALSE(r.Failed(t));
    r.AnsweredEmpty("other");
    EXPECT_FALSE(r.Failed(t));
}

// A request the parent dropped must not hide failures for ever.
TEST(DataRequests, NeverAnsweredRequestIsForgotten) {
    DataRequests                      r;
    const DataRequests::Clock::time_point t0{std::chrono::hours(1)};
    r.Done(r.Sent("h", t0));
    const auto later = r.Sent("h", t0 + DataRequests::kAnswerLimit + milliseconds(1));
    r.AnsweredEmpty("h");
    EXPECT_TRUE(r.Failed(later));
}

TEST(DataRequests, EarlierErrorCountsOnceTheOldRequestIsForgotten) {
    DataRequests                          r;
    const DataRequests::Clock::time_point t0{std::chrono::hours(1)};
    r.Done(r.Sent("old", t0));
    const auto current = r.Sent("new", t0 + milliseconds(1000));
    r.AnsweredWithError();
    r.DropLost(t0 + DataRequests::kAnswerLimit - milliseconds(1));
    EXPECT_FALSE(r.Failed(current));
    r.DropLost(t0 + DataRequests::kAnswerLimit);
    EXPECT_TRUE(r.Failed(current));
}

// Nothing else happens when the old request reaches the limit.
TEST(ProvideWait, WaitNoticesThatAnOldRequestIsForgotten) {
    State                        s;
    std::unique_lock<std::mutex> lock(s.mu);
    s.requests.Done(s.requests.Sent(
        "old", DataRequests::Clock::now() - DataRequests::kAnswerLimit + milliseconds(100)));
    const auto ticket = s.requests.Sent("h");
    s.requests.AnsweredWithError();
    EXPECT_EQ(AsInt(WaitForProvidedData(s, lock, "h", ticket, milliseconds(5000))),
              AsInt(ProvideOutcome::Failed));
}

TEST(RecentFailure, CoversTheSameContentForAMoment) {
    RecentFailure                          f;
    const RecentFailure::Clock::time_point t0{std::chrono::hours(1)};
    EXPECT_FALSE(f.Covers("", t0));
    f.Note("h", t0);
    EXPECT_TRUE(f.Covers("h", t0 + milliseconds(1000)));
    EXPECT_FALSE(f.Covers("other", t0));
    EXPECT_FALSE(f.Covers("h", t0 + milliseconds(2000)));
    f.Note("h", t0);
    f.Clear();
    EXPECT_FALSE(f.Covers("h", t0));
}
