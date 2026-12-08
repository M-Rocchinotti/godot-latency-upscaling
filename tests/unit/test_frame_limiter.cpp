// The frame-rate limit when the Reflex sleep was skipped: how long the main loop waits instead.
#include "reflex/frame_limiter.h"
#include "test_framework.h"

using namespace lu::reflex;

TEST(frame_limiter_waits_out_the_interval_when_reflex_did_not_sleep) {
	// 60 fps limit (16667 us), the last frame started at t = 1 s, 4 ms of work so far.
	FallbackLimit l = fallback_frame_limit(false, 16667, 1000000, 1004000);
	CHECK_EQ(l.wait_us, 12667u);
	CHECK_EQ(l.frame_start_us, 1016667u); // the next frame starts when the interval is over
	// The frame took longer than the interval: no wait, the next frame starts now.
	l = fallback_frame_limit(false, 16667, 1000000, 1030000);
	CHECK_EQ(l.wait_us, 0u);
	CHECK_EQ(l.frame_start_us, 1030000u);
	// Exactly on time.
	l = fallback_frame_limit(false, 16667, 1000000, 1016667);
	CHECK_EQ(l.wait_us, 0u);
	// A late wake-up does not accumulate: the frame after one that started on schedule is measured
	// from the schedule, not from when the wait really returned.
	l = fallback_frame_limit(false, 10000, 1000000, 1002000);
	CHECK_EQ(l.wait_us, 8000u);
	l = fallback_frame_limit(false, 10000, l.frame_start_us, 1011500); // woke 1.5 ms late
	CHECK_EQ(l.wait_us, 8500u);
	CHECK_EQ(l.frame_start_us, 1020000u);
	// An early wake-up does not either (Windows' Sleep returns up to a timer tick early): the frame then
	// starts before its scheduled start and must still wait for the end of its own interval. (Taking
	// "the scheduled start is in the future" for a broken clock let every such frame run unpaced.)
	l = fallback_frame_limit(false, 10000, 1020000, 1019600); // woke 0.9 ms early, 0.5 ms of work
	CHECK_EQ(l.wait_us, 10400u);
	CHECK_EQ(l.frame_start_us, 1030000u);
}

TEST(frame_limiter_never_adds_to_a_reflex_sleep) {
	// The Reflex sleep ran (the driver paced the frame): nothing is added, whatever the clock says.
	FallbackLimit l = fallback_frame_limit(true, 16667, 1000000, 1004000);
	CHECK_EQ(l.wait_us, 0u);
	CHECK_EQ(l.frame_start_us, 1004000u);
	l = fallback_frame_limit(true, 100000, 1000000, 1000001);
	CHECK_EQ(l.wait_us, 0u);
}

TEST(frame_limiter_does_nothing_without_a_limit_or_a_previous_frame) {
	CHECK_EQ(fallback_frame_limit(false, 0, 1000000, 1004000).wait_us, 0u); // no limit
	CHECK_EQ(fallback_frame_limit(false, 0, 1000000, 1004000).frame_start_us, 1004000u);
	const FallbackLimit first = fallback_frame_limit(false, 16667, 0, 5000); // the first frame
	CHECK_EQ(first.wait_us, 0u);
	CHECK_EQ(first.frame_start_us, 5000u);
	// A clock that went backwards (a start more than one interval in the future) must not stall the loop.
	const FallbackLimit back = fallback_frame_limit(false, 16667, 2000000, 1000000);
	CHECK_EQ(back.wait_us, 0u);
	CHECK_EQ(back.frame_start_us, 1000000u);
	// The wait is never as long as two intervals, whatever the two times are.
	for (uint64_t now = 800000; now < 1300000; now += 777) {
		CHECK(fallback_frame_limit(false, 100000, 1000000, now).wait_us < 200000u);
	}
}
