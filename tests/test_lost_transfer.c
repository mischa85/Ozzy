/* SPDX-License-Identifier: MIT */
/*
 * Transfers the bus refuses (the Xone:2D's engine, 48 kHz): a refused PCM transfer leaves a hole
 * in the ring's order while the others go on completing, so the ring runs ahead of the clock and
 * the watchdog has to report it; so it does when every MIDI IN read is lost, which nothing else
 * shows. The recovery queues them all again.
 */
#include "fake_bus.h"
#include "check.h"
#include <stdlib.h>

#define PCM_OUT 0x05
#define PCM_IN  0x86
#define MIDI_IN 0x83
#define MS      1000                /* 1 tick = 1 us */

static struct ozzy_shared_memory shm;
static struct fake_bus fb;

static void run_for(struct ozzy_engine *e, unsigned int n)
{
	uint64_t gap = (uint64_t)shm.info.transfer_frames[OZZY_PCM_OUT] * 1000000 / 48000;
	struct fake_xfer x;

	while (n && fake_bus_pop(&fb, &x)) {
		if (x.pipe == PCM_OUT) {
			fb.now += gap;
			n--;
		}
		fake_bus_complete(&fb, e, &x, NULL, NULL);
	}
}

static void refused(struct ozzy_engine *e, uint8_t pipe, unsigned int count, const char *what)
{
	run_for(e, 100);
	CHECK(ozzy_engine_watch(e) == 0, "%s: reported before", what);
	fb.fail_pipe = pipe;
	fb.fail_count = count;
	run_for(e, 100);
	CHECK(fb.fail_count == 0, "%s: %u not refused", what, fb.fail_count);
	CHECK(ozzy_engine_watch(e) == pipe, "%s: lost and not reported", what);
	CHECK(ozzy_engine_recover(e), "%s: recovery", what);
	run_for(e, 100);
	CHECK(ozzy_engine_watch(e) == 0, "%s: still reported after the recovery", what);
	fb.now += (OZZY_WATCH_RECOVER_S + 1) * 1000ull * MS;   /* past the limit between recoveries */
	run_for(e, 100);
}

int main(void)
{
	const struct ozzy_device *model = ozzy_device_lookup(0x0A4A, 0xFF01);
	struct ozzy_engine *e = ozzy_engine_init(malloc(ozzy_engine_size(model)), model);

	fake_bus_init(&fb, &shm, false, NULL);
	fb.hz = 1000000;
	fb.now = 5000 * MS;
	ozzy_engine_set_endpoint(e, OZZY_PIPE_PCM_OUT, PCM_OUT, 2, 512, 0);
	ozzy_engine_set_endpoint(e, OZZY_PIPE_PCM_IN, PCM_IN, 2, 512, 0);
	ozzy_engine_set_endpoint(e, OZZY_PIPE_MIDI_IN, MIDI_IN, 2, 512, 0);
	ozzy_engine_attach(e, &fb.bus, &shm);
	ozzy_engine_set_anchors(e, true);
	ozzy_engine_change_rate(e, 48000);
	CHECK(ozzy_engine_start(e), "start");
	run_for(e, 1000);

	refused(e, PCM_OUT, 1, "one PCM out transfer");
	refused(e, PCM_IN, 1, "one PCM in transfer");
	refused(e, MIDI_IN, 4, "every MIDI in read");

	ozzy_engine_stop(e);
	free(e);
	return CHECK_DONE("lost transfer");
}
