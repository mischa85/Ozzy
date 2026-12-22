/* SPDX-License-Identifier: MIT */
/*
 * The engine: one factory for every platform, and what all families share.
 *
 * Copyright (C) 2024 Marcel Bierling <marcel@hackerman.art>
 */

#include "ozzy_engine.h"
#include "../shared/ozzy_log.h"
#include "../devices/ploytec/ploytec_engine.h"
#include "../devices/ploytec/ploytec_isoc_engine.h"
#include "../devices/ploytec/ploytec_us3xx_engine.h"
#include "../devices/usbmidi/usb_midi_engine.h"

size_t ozzy_engine_size(const struct ozzy_device *model)
{
	switch (model->family) {
	case OZZY_FAMILY_PLOYTEC_XONE:  return sizeof(struct ploytec_engine);
	case OZZY_FAMILY_PLOYTEC_ISOC:  return sizeof(struct ploytec_isoc_engine);
	case OZZY_FAMILY_USB_MIDI:      return sizeof(struct usb_midi_engine);
	case OZZY_FAMILY_PLOYTEC_US3XX: return sizeof(struct ploytec_us3xx_engine);
	default:                        return 0;
	}
}

struct ozzy_engine *ozzy_engine_init(void *mem, const struct ozzy_device *model)
{
	size_t size = ozzy_engine_size(model);

	if (!mem || !size)
		return NULL;
	memset(mem, 0, size);
	switch (model->family) {
	case OZZY_FAMILY_PLOYTEC_XONE:
		ploytec_engine_init((struct ploytec_engine *)mem, model);
		break;
	case OZZY_FAMILY_PLOYTEC_ISOC:
		ploytec_isoc_engine_init((struct ploytec_isoc_engine *)mem, model);
		break;
	case OZZY_FAMILY_USB_MIDI:
		usb_midi_engine_init((struct usb_midi_engine *)mem, model);
		break;
	case OZZY_FAMILY_PLOYTEC_US3XX:
		ploytec_us3xx_engine_init((struct ploytec_us3xx_engine *)mem, model);
		break;
	}
	((struct ozzy_engine *)mem)->in_channels = model->in_channels;
	((struct ozzy_engine *)mem)->out_channels = model->out_channels;
	return (struct ozzy_engine *)mem;
}

bool ozzy_engine_probe(struct ozzy_engine *e)
{
	return e->ops->probe ? e->ops->probe(e) : true;
}

/* The routing from the route settings (common/ozzy_settings.h) */
static void update_routes(struct ozzy_engine *e)
{
	uint32_t available = 0;
	unsigned int i;

	for (i = 0; i < OZZY_NUM_SETTINGS; i++)
		if (ozzy_engine_has_setting(e, i))
			available |= 1u << i;
	ozzy_settings_route(&e->in_route, &e->settings, available, true, e->in_channels);
	ozzy_settings_route(&e->out_route, &e->settings, available, false, e->out_channels);
}

void ozzy_engine_attach(struct ozzy_engine *e, const struct ozzy_bus *bus, volatile struct ozzy_shared_memory *shm)
{
	struct ozzy_engine_memory *m = &e->mem;
	unsigned int i;

	ozzy_engine_free_memory(e);
	e->bus = bus;
	e->shm = shm;
	memset((void *)&shm->stats, 0, sizeof(shm->stats));
	shm->stats.version = OZZY_STATS_VERSION;
	shm->stats.size = sizeof(shm->stats);
	memset(e->stats_last, 0, sizeof(e->stats_last));
	memset(e->stats_late, 0, sizeof(e->stats_late));
	shm->magic = OZZY_MAGIC;
	shm->version = OZZY_SHARED_VERSION;
	shm->vendor_id = e->model->vid;
	shm->product_id = e->model->pid;
	if (!shm->product_name[0])
		ozzy_strlcpy((char *)shm->product_name, e->model->name, sizeof(shm->product_name));
	ozzy_settings_defaults(&e->settings);
	for (i = 0; i < OZZY_NUM_SETTINGS; i++)
		e->settings.value[i] = ozzy_engine_setting_default(e, i);
	update_routes(e);

	/* Transfers in the shared memory: the PCM rings the HAL reads and writes (laid out at start) */
	memset(m, 0, sizeof(*m));
	m->pcm_out_ring = (uint8_t *)shm->audio.output_buffer;
	m->pcm_out_ring_bytes = sizeof(shm->audio.output_buffer);
	m->pcm_in_ring = (uint8_t *)shm->audio.input_buffer;
	m->pcm_in_ring_bytes = sizeof(shm->audio.input_buffer);
	m->pcm_out_slots = m->pcm_in_slots = 1;
	m->isoc_in = (uint8_t *)shm->isoc_in_usb_buffer;
	m->isoc_in_size = sizeof(shm->isoc_in_usb_buffer);
	m->midi_in = (uint8_t *)shm->midi_in_usb_buffer;
	m->midi_out = (uint8_t *)shm->midi_out_usb_buffer;
}

uint32_t ozzy_engine_setting_quirks(const struct ozzy_engine *e)
{
	return e->ops->setting_quirks ? e->ops->setting_quirks(e) : e->model->quirks;
}

unsigned int ozzy_engine_setting_values(const struct ozzy_engine *e, unsigned int id)
{
	return ozzy_setting_values(ozzy_engine_setting_quirks(e), e->in_channels, e->out_channels, id);
}

uint32_t ozzy_engine_pcm_step(const struct ozzy_engine *e, enum ozzy_pcm_dir dir)
{
	const struct ozzy_engine_pipe *p = &e->pipe[dir == OZZY_PCM_OUT ? OZZY_PIPE_PCM_OUT : OZZY_PIPE_PCM_IN];

	if (!e->shm)
		return 0;
	return ozzy_pcm_step(p->transfer_type, p->max_packet_size, dir == OZZY_PCM_OUT ?
			     e->shm->audio.output_bytes_per_frame : e->shm->audio.input_bytes_per_frame);
}

bool ozzy_engine_has_setting(const struct ozzy_engine *e, unsigned int id)
{
	return ozzy_engine_setting_values(e, id) > 0;
}

enum ozzy_setting_change ozzy_engine_change_setting(struct ozzy_engine *e, unsigned int id, unsigned int value)
{
	if (id >= OZZY_NUM_SETTINGS || value >= ozzy_engine_setting_values(e, id))
		return OZZY_SETTING_INVALID;
	if (!ozzy_setting_value_fits(id, value, ozzy_engine_pcm_step(e, OZZY_PCM_OUT), ozzy_engine_pcm_step(e, OZZY_PCM_IN))) {
		ozzy_log("%s: %s isn't whole packets of the endpoint", ozzy_setting_descs[id].name,
			 ozzy_setting_descs[id].value_names[value]);
		return OZZY_SETTING_INVALID;
	}
	if (e->settings.value[id] == value)
		return OZZY_SETTING_SAME;
	ozzy_log("%s: %s", ozzy_setting_descs[id].name, ozzy_setting_descs[id].value_names[value]);
	ozzy_engine_set_setting(e, id, (uint8_t)value);
	return ozzy_setting_descs[id].kind == OZZY_SETTING_DEVICE ? OZZY_SETTING_RESTART : OZZY_SETTING_ROUTED;
}

enum ozzy_setting_change ozzy_engine_change_rate(struct ozzy_engine *e, uint32_t rate)
{
	uint32_t rates[OZZY_MAX_RATES], current = e->shm ? e->shm->audio.sample_rate : 0;
	unsigned int i, n = ozzy_engine_host_rates(e, rates);

	for (i = 0; i < n && rates[i] != rate; i++)
		;
	if (i == n) {
		if (e->shm && e->shm->audio.settings.clock_locked)
			ozzy_log("%u Hz: locked to S/PDIF at %u Hz", rate, (unsigned int)e->shm->audio.settings.lock_rate);
		else
			ozzy_log("%u Hz: not a rate the device has", rate);
		return OZZY_SETTING_INVALID;
	}
	if (rate == current)
		return OZZY_SETTING_SAME;
	ozzy_log("sample rate %u -> %u Hz", current, rate);
	ozzy_engine_set_rate(e, rate);
	return OZZY_SETTING_RESTART;
}

uint32_t ozzy_engine_pcm_layout(struct ozzy_engine *e, enum ozzy_pcm_dir dir, uint32_t bytes)
{
	struct ozzy_engine_memory *m = &e->mem;
	uint8_t *ring = dir == OZZY_PCM_OUT ? m->pcm_out_ring : m->pcm_in_ring;
	uint32_t ring_bytes = dir == OZZY_PCM_OUT ? m->pcm_out_ring_bytes : m->pcm_in_ring_bytes;
	uint32_t places;

	if (!bytes)
		return 0;
	if (ring)
		places = ring_bytes / bytes;
	else
		places = bytes <= OZZY_PCM_SLOT_MIN ? OZZY_PCM_OWN_SLOTS : 0;
	if (!places)
		return 0;
	if (dir == OZZY_PCM_OUT) {
		m->pcm_out_slots = places;
		m->pcm_out_stride = bytes;
	} else {
		m->pcm_in_slots = places;
		m->pcm_in_stride = bytes;
	}
	return places;
}

/* struct ozzy_info has one pipe per role */
typedef char ozzy_info_pipes_match[((int)OZZY_INFO_PIPES == (int)OZZY_PIPE_ROLES) ? 1 : -1];

/* --- The shared memory's stats (ozzy_stats.h) --- */

/* A completion later than this past the queued transfers' time is late: jitter, not a stop */
#define OZZY_STATS_JITTER_US 1000

static int stats_dir(const struct ozzy_engine *e, uint8_t pipe)
{
	if (pipe && pipe == e->pipe[OZZY_PIPE_PCM_OUT].address)
		return OZZY_PCM_OUT;
	if (pipe && pipe == e->pipe[OZZY_PIPE_PCM_IN].address)
		return OZZY_PCM_IN;
	return -1;
}

/* At a start: each direction's late gap, the transfers it keeps queued plus the jitter */
static void stats_start(struct ozzy_engine *e)
{
	static const enum ozzy_pipe_role roles[OZZY_PCM_DIRS] = { OZZY_PIPE_PCM_OUT, OZZY_PIPE_PCM_IN };
	uint64_t hz = ozzy_bus_time_hz(e->bus);
	uint32_t rate = e->shm->audio.sample_rate;
	unsigned int dir;

	for (dir = 0; dir < OZZY_PCM_DIRS; dir++) {
		uint64_t frames = (uint64_t)e->report.in_flight[roles[dir]] *
				  ozzy_engine_transfer_frames(e, (enum ozzy_pcm_dir)dir);

		e->stats_last[dir] = 0;
		e->stats_late[dir] = hz && rate && frames ?
			ozzy_div_u64(frames * hz, rate) + ozzy_div_u64(hz * OZZY_STATS_JITTER_US, 1000000) : 0;
	}
}

void ozzy_engine_stats_complete(struct ozzy_engine *e, uint8_t pipe, int status, uint32_t failed)
{
	int dir = stats_dir(e, pipe);
	volatile struct ozzy_stats_dir *s;
	bool incident = false;
	uint64_t now, hz;

	if (dir < 0 || !e->shm || !e->bus)
		return;
	if (status == OZZY_STATUS_ABORTED) {   /* a stop: what follows is no gap */
		e->stats_last[dir] = 0;
		return;
	}
	s = &e->shm->stats.dir[dir];
	now = ozzy_bus_time(e->bus);
	hz = ozzy_bus_time_hz(e->bus);
	if (e->stats_last[dir] && now > e->stats_last[dir] && hz) {
		uint64_t gap = now - e->stats_last[dir];
		uint64_t us = ozzy_div_u64(gap * 1000000, hz);

		if (us > s->max_gap_us)
			s->max_gap_us = us > 0xffffffffu ? 0xffffffffu : (uint32_t)us;
		if (e->stats_late[dir] && gap > e->stats_late[dir]) {
			s->late++;
			incident = true;
		}
	}
	e->stats_last[dir] = now;
	s->transfers++;
	if (status != 0) {
		s->errors++;
		incident = true;
	}
	if (failed) {
		s->short_transfers += failed;
		incident = true;
	}
	if (incident)
		ozzy_bus_stats_changed(e->bus);
}

void ozzy_engine_stats_short(struct ozzy_engine *e, enum ozzy_pcm_dir dir)
{
	if (!e->shm)
		return;
	e->shm->stats.dir[dir].short_transfers++;
	ozzy_bus_stats_changed(e->bus);
}

void ozzy_engine_stats_recovery(struct ozzy_engine *e, bool streaming)
{
	if (!e->shm)
		return;
	e->shm->stats.recoveries++;
	if (!streaming)
		e->shm->stats.recovery_failures++;
	ozzy_bus_stats_changed(e->bus);
}

bool ozzy_engine_start(struct ozzy_engine *e)
{
	e->streaming = false;
	memset(&e->report, 0, sizeof(e->report));
	e->lost_pipe = 0;
	e->midi_in_lost = 0;
	if (!e->ops->start(e))
		return false;
	e->starts++;
	ozzy_engine_publish_info(e);
	stats_start(e);
	/* A start takes longer than the watchdog's limit: it counts from here */
	e->watch_start = ozzy_bus_time(e->bus);
	e->streaming = true;
	return true;
}

/* --- Stall watchdog, sleep and wake --- */

uint8_t ozzy_engine_watch(struct ozzy_engine *e)
{
	static const enum ozzy_pipe_role roles[OZZY_PCM_DIRS] = { OZZY_PIPE_PCM_OUT, OZZY_PIPE_PCM_IN };
	uint64_t now, hz, last;
	unsigned int dir;

	if (!e->streaming || !e->bus)
		return 0;
	hz = ozzy_bus_time_hz(e->bus);
	if (!hz)
		return 0;
	now = ozzy_bus_time(e->bus);
	if (e->lost_pipe) {
		if (e->watch_recovered && now - e->watch_recovered < hz * OZZY_WATCH_RECOVER_S)
			return 0;
		e->watch_recovered = now;
		ozzy_log("pipe 0x%02x: lost a transfer, recovering the device", e->lost_pipe);
		return e->lost_pipe;
	}
	for (dir = 0; dir < OZZY_PCM_DIRS; dir++) {
		uint8_t address = e->pipe[roles[dir]].address;

		if (!address)
			continue;
		/* The last completion since the start (another CPU may just have made one later than @now) */
		last = e->stats_last[dir] > e->watch_start ? e->stats_last[dir] : e->watch_start;
		if (last >= now || now - last <= ozzy_div_u64(hz * OZZY_WATCH_DEAD_MS, 1000))
			continue;
		if (e->watch_recovered && now - e->watch_recovered < hz * OZZY_WATCH_RECOVER_S)
			return 0;
		e->watch_recovered = now;
		ozzy_log("pipe 0x%02x: no completion for %u ms, recovering the device", address,
			 (unsigned int)ozzy_div_u64((now - last) * 1000, hz));
		return address;
	}
	return 0;
}

bool ozzy_engine_recover(struct ozzy_engine *e)
{
	bool streaming;

	ozzy_engine_suspend(e);
	if (e->bus->ops->reset)
		e->bus->ops->reset(e->bus->ctx);
	streaming = ozzy_engine_start(e);
	ozzy_log("recovered: %s", streaming ? "streaming" : "start failed");
	if (!streaming)
		ozzy_engine_stop(e);
	ozzy_engine_stats_recovery(e, streaming);
	return streaming;
}

void ozzy_engine_sleep(struct ozzy_engine *e)
{
	if (!e->streaming)
		return;
	ozzy_log("sleep: suspending");
	ozzy_engine_suspend(e);
	e->sleeping = true;
}

bool ozzy_engine_wake(struct ozzy_engine *e)
{
	if (!e->sleeping)
		return e->streaming;
	e->sleeping = false;
	ozzy_log("wake: starting again");
	if (ozzy_engine_start(e))   /* a restart: it selects the interfaces again */
		return true;
	ozzy_log("start after wake failed");
	ozzy_engine_stop(e);
	return false;
}

void ozzy_engine_publish_info(struct ozzy_engine *e)
{
	volatile struct ozzy_shared_memory *shm = e->shm;
	const struct ozzy_device *model = e->model;
	const struct ozzy_engine_report *r = &e->report;
	struct ozzy_device every_rate;
	struct ozzy_info info;
	uint32_t rates[OZZY_MAX_RATES], hz[OZZY_MAX_RATES];
	unsigned int i, k, n, nall;

	if (!shm)
		return;
	memset(&info, 0, sizeof(info));
	info.version = OZZY_INFO_VERSION;
	info.size = sizeof(info);
	info.starts = e->starts;
	info.vendor_id = model->vid;
	info.product_id = model->pid;
	info.family = model->family;
	info.status = model->status;
	info.usb_speed = e->usb_speed;
	info.interface_count = e->profile.interface_count < 4 ? e->profile.interface_count : 4;
	for (i = 0; i < info.interface_count; i++) {
		info.interfaces[i] = e->profile.interfaces[i];
		info.alt_settings[i] = e->profile.alt_settings[i];
	}
	info.output = r->output;
	info.feedback = r->feedback;
	info.firmware_valid = r->firmware_valid;
	info.firmware_chip = r->firmware_chip;
	memcpy(info.firmware, r->firmware, sizeof(info.firmware));
	info.input_selector_valid = r->input_selector_valid;
	info.input_selector = r->input_selector;
	info.clock_locked = shm->audio.settings.clock_locked;

	info.sample_rate = shm->audio.sample_rate;
	info.boot_rate = r->boot_rate;
	info.lock_rate = info.clock_locked ? shm->audio.settings.lock_rate : 0;
	info.device_rates = model->rates;
	/* The host rates as OZZY_RATE_* bits: their places among all the rates there are */
	memset(&every_rate, 0, sizeof(every_rate));
	every_rate.rates = (1u << OZZY_MAX_RATES) - 1;
	nall = ozzy_device_rates(&every_rate, hz);
	n = ozzy_engine_host_rates(e, rates);
	for (i = 0; i < n; i++)
		for (k = 0; k < nall; k++)
			if (rates[i] == hz[k])
				info.host_rates |= 1u << k;
	info.in_channels = e->in_channels;
	info.out_channels = e->out_channels;
	info.transfer_frames[OZZY_PCM_OUT] = e->out_channels ? ozzy_engine_transfer_frames(e, OZZY_PCM_OUT) : 0;
	info.transfer_frames[OZZY_PCM_IN] = e->in_channels ? ozzy_engine_transfer_frames(e, OZZY_PCM_IN) : 0;
	info.out_bytes_per_frame = e->out_channels ? shm->audio.output_bytes_per_frame : 0;
	info.in_bytes_per_frame = e->in_channels ? shm->audio.input_bytes_per_frame : 0;
	info.safety_offset_frames = shm->audio.safety_offset_frames;
	info.input_safety_offset_frames = e->in_channels ? (shm->audio.input_safety_offset_frames ?
				shm->audio.input_safety_offset_frames : shm->audio.safety_offset_frames) : 0;
	info.timestamp_frames = e->anchors && (e->out_channels || e->in_channels) ? shm->audio.timestamp_frames : 0;
	if (e->driver_version)
		ozzy_strlcpy(info.driver_version, e->driver_version, sizeof(info.driver_version));
	for (i = 0; i < OZZY_PIPE_ROLES; i++) {
		info.pipes[i].address = e->pipe[i].address;
		info.pipes[i].transfer_type = e->pipe[i].transfer_type;
		info.pipes[i].interval = e->pipe[i].interval;
		info.pipes[i].max_packet = e->pipe[i].max_packet_size;
		info.pipes[i].in_flight = e->pipe[i].address ? r->in_flight[i] : 0;
	}
	memcpy((void *)&shm->info, &info, sizeof(info));
}

void ozzy_engine_reselect(struct ozzy_engine *e)
{
	const struct ozzy_bus *bus = e->bus;
	unsigned int i;
	bool any = false;

	for (i = 0; i < e->profile.interface_count && i < 4; i++)
		any |= e->profile.alt_settings[i] != 0;
	if (!any || !bus || !bus->ops->reselect)
		return;
	if (!bus->ops->reselect(bus->ctx, e->profile.alt_settings))
		ozzy_log("selecting the alternate settings again failed");
}

bool ozzy_engine_restart(struct ozzy_engine *e)
{
	ozzy_engine_suspend(e);
	if (ozzy_engine_start(e))
		return true;
	ozzy_log("restart failed");
	ozzy_engine_stop(e);
	return false;
}

void ozzy_engine_set_setting(struct ozzy_engine *e, unsigned int id, uint8_t value)
{
	if (id >= OZZY_NUM_SETTINGS)
		return;
	e->settings.value[id] = value;
	if (ozzy_setting_descs[id].kind != OZZY_SETTING_DEVICE)
		update_routes(e);
}

void ozzy_engine_publish_settings(struct ozzy_engine *e, const struct ozzy_clock_status *clock)
{
	volatile struct ozzy_shared_memory *shm = e->shm;
	uint32_t available = 0;
	unsigned int i;

	if (!shm)
		return;
	for (i = 0; i < OZZY_NUM_SETTINGS; i++) {
		if (ozzy_engine_has_setting(e, i))
			available |= 1u << i;
		shm->audio.settings.value[i] = e->settings.value[i];
	}
	shm->audio.settings.available = available;
	shm->audio.settings.lock_rate = clock->locked ? clock->lock_rate : 0;
	shm->audio.settings.clock_locked = clock->locked;
}

const struct ozzy_pcm_ring *ozzy_engine_take_pcm_ring(struct ozzy_engine *e, enum ozzy_pcm_dir dir)
{
	const struct ozzy_pcm_ring *ring = (const struct ozzy_pcm_ring *)
		ozzy_load_acquire_ptr((const void *const volatile *)&e->pcm_ring_set[dir]);
	uint32_t channels = dir == OZZY_PCM_OUT ? e->out_channels : e->in_channels;

	if (ring != e->pcm_ring[dir]) {
		e->pcm_ring[dir] = ring;
		if (ring)
			e->pcm_pos[dir] = ring->start;
	}
	return ring && ring->frames && ring->channels == channels ? ring : NULL;
}

void ozzy_engine_plain_out(struct ozzy_engine *e, uint8_t *dst_ring, uint32_t dst_frames, uint64_t first,
			   uint32_t frames)
{
	const struct ozzy_pcm_ring *ring = ozzy_engine_take_pcm_ring(e, OZZY_PCM_OUT);
	uint32_t frame_bytes = e->out_channels * 3;
	uint32_t d = ozzy_mod_u64(first, dst_frames), r, f;

	if (!ring) {
		if (ozzy_engine_ring_platform(e))
			for (f = 0; f < frames; f++, d = d + 1 == dst_frames ? 0 : d + 1)
				memset(dst_ring + d * frame_bytes, 0, frame_bytes);
		return;
	}
	r = ozzy_mod_u64(e->pcm_pos[OZZY_PCM_OUT], ring->frames);
	for (f = 0; f < frames; f++) {
		if (e->out_route.identity)
			memcpy(dst_ring + d * frame_bytes, ring->base + r * frame_bytes, frame_bytes);
		else
			ozzy_route_frame(dst_ring + d * frame_bytes, ring->base + r * frame_bytes, &e->out_route, 2 * 3);
		if (++r == ring->frames)
			r = 0;
		if (++d == dst_frames)
			d = 0;
	}
	e->pcm_pos[OZZY_PCM_OUT] += frames;
	ozzy_bus_pcm_progress(e->bus, OZZY_PCM_OUT, e->pcm_pos[OZZY_PCM_OUT]);
}

void ozzy_engine_plain_in(struct ozzy_engine *e, const uint8_t *src, uint32_t frames)
{
	const struct ozzy_pcm_ring *ring = ozzy_engine_take_pcm_ring(e, OZZY_PCM_IN);
	uint32_t frame_bytes, r, f;

	if (!ring)
		return;
	frame_bytes = ring->channels * 3;
	r = ozzy_mod_u64(e->pcm_pos[OZZY_PCM_IN], ring->frames);
	for (f = 0; f < frames; f++) {
		uint8_t *dst = ring->base + r * frame_bytes;

		if (!src)
			memset(dst, 0, frame_bytes);
		else if (e->in_route.identity)
			memcpy(dst, src + f * frame_bytes, frame_bytes);
		else
			ozzy_route_frame(dst, src + f * frame_bytes, &e->in_route, 2 * 3);
		if (++r == ring->frames)
			r = 0;
	}
	e->pcm_pos[OZZY_PCM_IN] += frames;
}

void ozzy_engine_plain_in_done(struct ozzy_engine *e)
{
	if (ozzy_engine_take_pcm_ring(e, OZZY_PCM_IN))
		ozzy_bus_pcm_progress(e->bus, OZZY_PCM_IN, e->pcm_pos[OZZY_PCM_IN]);
}

void ozzy_engine_bind_endpoints(struct ozzy_engine *e, const struct ozzy_usb_endpoint *eps, unsigned int count,
				const struct ozzy_usb_endpoint *bound[OZZY_PIPE_ROLES])
{
	static const char *const types[] = { "control", "isoc", "bulk", "interrupt" };
	unsigned int role, i;

	for (i = 0; i < count; i++)
		ozzy_log("  interface %u: EP 0x%02x %-3s %-9s wMaxPacketSize %u x%u bInterval %u", eps[i].intf,
			 eps[i].address, (eps[i].address & 0x80) ? "IN" : "OUT", types[eps[i].attributes & 3],
			 eps[i].max_packet & 0x07FF, ((eps[i].max_packet >> 11) & 3) + 1, eps[i].interval);

	for (role = 0; role < OZZY_PIPE_ROLES; role++) {
		const struct ozzy_ep *spec = &e->profile.pipes[role];
		const struct ozzy_usb_endpoint *ep = NULL;

		bound[role] = NULL;
		if (!spec->address && !spec->types)
			continue;
		for (i = 0; i < count && !ep; i++) {
			if (eps[i].intf != spec->intf)
				continue;
			if (spec->address ? eps[i].address == spec->address :
					    ozzy_ep_matches(spec, eps[i].address, eps[i].attributes))
				ep = &eps[i];
		}
		if (!ep) {
			ozzy_log("  no endpoint for pipe role %u on interface %u", role, spec->intf);
			continue;
		}
		bound[role] = ep;
		ozzy_engine_set_endpoint(e, (enum ozzy_pipe_role)role, ep->address, ep->attributes & 3,
					 ozzy_usb_endpoint_bytes(ep), ep->interval);
	}
}

static uint8_t *alloc_zeroed(const struct ozzy_allocator *a, size_t size, bool *ok)
{
	uint8_t *p = (uint8_t *)a->alloc(a->ctx, size);

	if (p)
		memset(p, 0, size);
	else
		*ok = false;
	return p;
}

bool ozzy_engine_alloc_memory(struct ozzy_engine *e, const struct ozzy_allocator *a)
{
	const struct ozzy_engine_pipe *out = &e->pipe[OZZY_PIPE_PCM_OUT];
	const struct ozzy_engine_pipe *fb = &e->pipe[OZZY_PIPE_FEEDBACK];
	uint32_t fb_bytes = fb->transfer_type == 1 && fb->max_packet_size > 4 ? fb->max_packet_size : 4;
	struct ozzy_engine_memory *m = &e->mem;
	bool ok = true;
	unsigned int i;

	ozzy_engine_free_memory(e);
	memset(m, 0, sizeof(*m));
	e->allocator = a;
	for (i = 0; i < OZZY_PCM_OWN_SLOTS; i++) {
		m->pcm_out[i] = alloc_zeroed(a, OZZY_PCM_SLOT_MIN, &ok);
		m->pcm_in[i] = alloc_zeroed(a, OZZY_PCM_SLOT_MIN, &ok);
	}
	m->pcm_out_slots = m->pcm_in_slots = OZZY_PCM_OWN_SLOTS;
	if (out->transfer_type == 1 && out->max_packet_size) {
		/* One OUT transfer: at most a packet per microframe, each at most the bytes per interval */
		m->isoc_out_size = OZZY_DMA_ROUND(OZZY_MAX_ISOC_PACKETS * out->max_packet_size);
		for (i = 0; i < ISOC_OUT_TRANSFERS; i++)
			m->isoc_out[i] = alloc_zeroed(a, m->isoc_out_size, &ok);
	}
	m->isoc_in_size = ISOC_FB_TRANSFERS * OZZY_DMA_ROUND(OZZY_MAX_ISOC_PACKETS * fb_bytes);
	m->isoc_in = alloc_zeroed(a, m->isoc_in_size, &ok);
	m->midi_in = alloc_zeroed(a, OZZY_MIDI_IN_SIZE, &ok);
	m->midi_out = alloc_zeroed(a, OZZY_DMA_ROUND(OZZY_MIDI_OUT_SIZE), &ok);
	if (!ok)
		ozzy_engine_free_memory(e);
	return ok;
}

void ozzy_engine_free_memory(struct ozzy_engine *e)
{
	const struct ozzy_allocator *a = e->allocator;
	struct ozzy_engine_memory *m = &e->mem;
	unsigned int i;

	if (!a)
		return;
	for (i = 0; i < OZZY_PCM_OWN_SLOTS; i++) {
		if (m->pcm_out[i])
			a->free(a->ctx, m->pcm_out[i]);
		if (m->pcm_in[i])
			a->free(a->ctx, m->pcm_in[i]);
	}
	for (i = 0; i < ISOC_OUT_TRANSFERS; i++)
		if (m->isoc_out[i])
			a->free(a->ctx, m->isoc_out[i]);
	if (m->isoc_in)
		a->free(a->ctx, m->isoc_in);
	if (m->midi_in)
		a->free(a->ctx, m->midi_in);
	if (m->midi_out)
		a->free(a->ctx, m->midi_out);
	memset(m, 0, sizeof(*m));
	e->allocator = NULL;
}
