/* SPDX-License-Identifier: MIT */
/*
 * Ploytec Vendor Handshake
 *
 * Copyright (C) 2024 Marcel Bierling <marcel@hackerman.art>
 */

#if defined(__KERNEL__) && defined(__linux__)
#include <linux/errno.h>
#elif defined(KERNEL)
#include <sys/errno.h>
#elif defined(_KERNEL_MODE)
/* The Windows kernel has no errno.h; the values only travel between Ozzy's own code */
#define EIO     5
#define EINVAL  22
#else
#include <errno.h>
#endif

#include "ploytec_handshake.h"

/* Endpoint addresses with direction bit, for clear_halt */
#define PLOYTEC_EP_ADDR_PCM_IN   (PLOYTEC_EP_PCM_IN | 0x80)
#define PLOYTEC_EP_ADDR_PCM_OUT  PLOYTEC_EP_PCM_OUT

#if defined(__GNUC__) || defined(__clang__)
static void hs_log(const struct ploytec_host_ops *ops, void *ctx, bool error, const char *fmt, ...)
	__attribute__((format(printf, 4, 5)));
#endif

static void hs_log(const struct ploytec_host_ops *ops, void *ctx, bool error, const char *fmt, ...)
{
	va_list args;

	va_start(args, fmt);
	ops->vlog(ctx, error, fmt, args);
	va_end(args);
}

/*
 * hs_read_firmware - Vendor request 'V': firmware version.
 */
static int hs_read_firmware(const struct ploytec_host_ops *ops, void *ctx,
			    struct ploytec_firmware_version *fw)
{
	uint8_t buf[15] = { 0 };
	int ret;

	ret = ops->control(ctx, PLOYTEC_REQTYPE_VENDOR_IN, PLOYTEC_CMD_FIRMWARE,
			   0, 0, buf, sizeof(buf));
	if (ret < 0)
		return ret;

	*fw = ploytec_parse_firmware(buf);
	hs_log(ops, ctx, false, "firmware: v1.%u.%u (chip ID: 0x%02X)",
	       fw->major, fw->minor, fw->chip_id);
	return 0;
}

/*
 * hs_read_status - Vendor request 'I', wIndex 0: AJ input selector.
 * See ploytec_aj_input_status for confirmed vs partially understood bits.
 */
static int hs_read_status(const struct ploytec_host_ops *ops, void *ctx, uint8_t *status)
{
	struct ploytec_aj_input_status st;
	uint8_t buf[1] = { 0 };
	int ret;

	ret = ops->control(ctx, PLOYTEC_REQTYPE_VENDOR_IN, PLOYTEC_CMD_STATUS,
			   0, PLOYTEC_REG_AJ_INPUT_SEL, buf, sizeof(buf));
	if (ret < 0)
		return ret;

	*status = buf[0];
	ploytec_decode_aj_input(buf[0], &st);
	hs_log(ops, ctx, false, "status: 0x%02X [InputSel:%d] [DigLock:%d] [mode: %d%d%d%d%d%d]",
	       st.raw, st.input_select, st.digital_lock,
	       st.mode7, st.mode6, st.mode5, st.mode4, st.mode3, st.mode0);
	return 0;
}

/*
 * hs_read_rate - UAC1 endpoint GET_CUR: current sample rate.
 */
static int hs_read_rate(const struct ploytec_host_ops *ops, void *ctx, uint32_t *rate)
{
	uint8_t buf[3] = { 0 };
	int ret;

	ret = ops->control(ctx, PLOYTEC_CMD_GET_RATE_TYPE, PLOYTEC_CMD_GET_RATE_REQ,
			   0x0100, 0, buf, sizeof(buf));
	if (ret < 0)
		return ret;

	*rate = ploytec_decode_rate(buf);
	hs_log(ops, ctx, false, "hardware sample rate: %u Hz (raw: %02X %02X %02X)",
	       *rate, buf[0], buf[1], buf[2]);
	return 0;
}

/*
 * hs_set_rate - UAC1 endpoint SET_CUR to the PCM IN, then the PCM OUT endpoint.
 */
static int hs_set_rate(const struct ploytec_host_ops *ops, void *ctx, uint32_t rate,
		       const struct ploytec_rate_endpoints *eps)
{
	uint8_t buf[3];
	int ret;

	ploytec_encode_rate(rate, buf);
	ret = ops->control(ctx, PLOYTEC_CMD_SET_RATE_TYPE, PLOYTEC_CMD_SET_RATE_REQ,
			   0x0100, eps->pcm_in, buf, sizeof(buf));
	if (ret < 0)
		return ret;

	ploytec_encode_rate(rate, buf);
	return ops->control(ctx, PLOYTEC_CMD_SET_RATE_TYPE, PLOYTEC_CMD_SET_RATE_REQ,
			    0x0100, eps->pcm_out, buf, sizeof(buf));
}

/*
 * hs_confirm_status - Read-modify-write the AJ input selector, as the official
 * setAJDMAInputChannels does at every stream start (bulkAudioRun): writes the status
 * byte back with bits 5 and 4 set (sign-extended into wValue), which arms the
 * device for streaming. Sent to every device.
 */
static int hs_confirm_status(const struct ploytec_host_ops *ops, void *ctx)
{
	uint8_t buf[1] = { 0 };
	uint16_t wvalue;
	int ret;

	ret = ops->control(ctx, PLOYTEC_REQTYPE_VENDOR_IN, PLOYTEC_CMD_STATUS,
			   0, PLOYTEC_REG_AJ_INPUT_SEL, buf, sizeof(buf));
	if (ret < 0)
		return ret;

	wvalue = ploytec_confirm_wvalue(buf[0]);
	ret = ops->control(ctx, PLOYTEC_REQTYPE_VENDOR_OUT, PLOYTEC_CMD_STATUS,
			   wvalue, PLOYTEC_REG_AJ_INPUT_SEL, 0, 0);
	if (ret < 0)
		return ret;

	hs_log(ops, ctx, false, "status confirmed (read=0x%02X, wrote wValue=0x%04X)",
	       buf[0], wvalue);
	return 0;
}

/*
 * hs_read_selector - 'I' wIndex 0, read again after 20 ms while the digital lock
 * bit is set (both selector routines of the official driver do this).
 */
static int hs_read_selector(const struct ploytec_host_ops *ops, void *ctx, uint8_t *val)
{
	int ret;

	ret = ops->control(ctx, PLOYTEC_REQTYPE_VENDOR_IN, PLOYTEC_CMD_STATUS,
			   0, PLOYTEC_REG_AJ_INPUT_SEL, val, 1);
	if (ret >= 0 && (*val & PLOYTEC_AJ_DIGITAL_LOCK_BIT)) {
		ops->sleep_ms(ctx, 20);
		ret = ops->control(ctx, PLOYTEC_REQTYPE_VENDOR_IN, PLOYTEC_CMD_STATUS,
				   0, PLOYTEC_REG_AJ_INPUT_SEL, val, 1);
	}
	return ret;
}

/*
 * hs_follow_lock - With the Automatic clock source: read the selector again and, if the
 * device reports lock to its S/PDIF input, the rate it locked to. The official updateAjInputSelector tries
 * up to 20 times while the rate reads 192000: it takes 192k only on a device with a
 * 192k alt setting, which no DIGITAL_IN device has, so a lasting 192000 counts as no
 * lock here. @clock is cleared first.
 */
static int hs_follow_lock(const struct ploytec_host_ops *ops, void *ctx,
			  struct ozzy_clock_status *clock)
{
	uint8_t buf[1] = { 0 };
	uint32_t rate = 0;
	int i, ret;

	clock->locked = false;
	clock->lock_rate = 0;

	ret = hs_read_selector(ops, ctx, buf);
	if (ret < 0)
		return ret;
	if (!ploytec_aj_locked(buf[0])) {
		hs_log(ops, ctx, false, "clock source automatic: no S/PDIF lock, internal (selector 0x%02X)", buf[0]);
		return 0;
	}

	for (i = 0; i < 20; i++) {
		ret = hs_read_rate(ops, ctx, &rate);
		if (ret < 0)
			return ret;
		if (rate != 192000)
			break;
		ops->sleep_ms(ctx, 10);
	}
	if (rate == 192000 || rate == 0) {
		hs_log(ops, ctx, true, "clock source automatic: S/PDIF lock, but the rate reads %u Hz", rate);
		return 0;
	}

	clock->locked = true;
	clock->lock_rate = rate;
	hs_log(ops, ctx, false, "clock source automatic: locked to S/PDIF at %u Hz", rate);
	return 0;
}

/*
 * hs_selector - The generic updateAjInputSelector of the official configurationDone:
 * bit 1 from the clock source (ploytec_aj_clock_byte), bit 0 cleared on OZZY_QUIRK_AJ_BIT0
 * devices, and the byte written back only if it changed, then wait 40 ms and read the
 * rate (the device may re-clock). The Xones report bit 1 set at power-up, so at the
 * default (Automatic) they get no write. On devices with digital in (OZZY_QUIRK_DIGITAL_IN;
 * the official driver forces lock off for the rest) with Automatic, @clock gets the lock
 * state and rate.
 */
static int hs_selector(const struct ploytec_host_ops *ops, void *ctx, uint32_t quirks,
		       uint8_t clock_source, struct ozzy_clock_status *clock)
{
	uint8_t buf[1] = { 0 };
	uint32_t rate;
	uint8_t want;
	int ret;

	ops->sleep_ms(ctx, 5);
	ret = hs_read_selector(ops, ctx, buf);
	if (ret < 0)
		return ret;

	want = ploytec_aj_clock_byte(buf[0], clock_source);
	if (quirks & OZZY_QUIRK_AJ_BIT0)
		want &= (uint8_t)~PLOYTEC_AJ_MODE0_BIT;
	if (want != buf[0]) {
		ret = ops->control(ctx, PLOYTEC_REQTYPE_VENDOR_OUT, PLOYTEC_CMD_STATUS,
				   (uint16_t)(int16_t)(int8_t)want, PLOYTEC_REG_AJ_INPUT_SEL, 0, 0);
		if (ret < 0)
			return ret;
		ops->sleep_ms(ctx, 40);
		hs_log(ops, ctx, false, "selector: read 0x%02X, wrote 0x%02X", buf[0], want);
	}
	if ((quirks & OZZY_QUIRK_DIGITAL_IN) && clock_source == OZZY_CLOCK_AUTOMATIC)
		return hs_follow_lock(ops, ctx, clock);
	return want != buf[0] ? hs_read_rate(ops, ctx, &rate) : 0;
}

/*
 * hs_digital_out_sel - writeDigitalOutSelector: 'I' wIndex 2 = AjExtData[4] (default 0),
 * no read first.
 */
static int hs_digital_out_sel(const struct ploytec_host_ops *ops, void *ctx)
{
	return ops->control(ctx, PLOYTEC_REQTYPE_VENDOR_OUT, PLOYTEC_CMD_STATUS,
			    0, PLOYTEC_REG_DIGITAL_OUT_SEL, 0, 0);
}

/*
 * hs_spdif_regs - The S/PDIF output registers 0x0D..0x11 writeDigitalOutMode wants for
 * @mode (AjExtData[3], enum ozzy_spdif_out_mode) at @rate, from the ones read (@old):
 *   mode 0 (default, consumer): 0x0D = 0x04, 0x0E = 0, 0x0F = 0, 0x10 = (old & 0xF0) | rate
 *     code (IEC 60958: 32k 3, 44.1k 0, 48k 2, 88.2k 8, 96k 0xA, 176.4k 0xC, 192k 0xE),
 *     0x11 = 0x0B
 *   mode 1 (professional): 0x0D = 0xC1 / 0x41 / 0x81 at 32k / 44.1k / 48k, 0x01 above (other
 *     rates: unchanged), 0x0E = 0, 0x0F = 0x2C, 0x10 = 0, 0x11 = 0x50 / 0x10 / 0x58 / 0x18
 *     at 88.2k / 96k / 176.4k / 192k, else 0
 */
static void hs_spdif_regs(uint8_t mode, uint32_t rate, const uint8_t *old, uint8_t *want)
{
	uint8_t code;

	want[1] = 0x00;
	if (mode == OZZY_SPDIF_OUT_PROFESSIONAL) {
		switch (rate) {
		case 32000:  want[0] = 0xC1; want[4] = 0x00; break;
		case 44100:  want[0] = 0x41; want[4] = 0x00; break;
		case 48000:  want[0] = 0x81; want[4] = 0x00; break;
		case 88200:  want[0] = 0x01; want[4] = 0x50; break;
		case 96000:  want[0] = 0x01; want[4] = 0x10; break;
		case 176400: want[0] = 0x01; want[4] = 0x58; break;
		case 192000: want[0] = 0x01; want[4] = 0x18; break;
		default:     want[0] = old[0]; want[4] = 0x00; break;
		}
		want[2] = 0x2C;
		want[3] = 0x00;
		return;
	}

	switch (rate) {
	case 32000:  code = 0x3; break;
	case 48000:  code = 0x2; break;
	case 88200:  code = 0x8; break;
	case 96000:  code = 0xA; break;
	case 176400: code = 0xC; break;
	case 192000: code = 0xE; break;
	default:     code = 0x0; break;  /* 44.1k */
	}
	want[0] = 0x04;
	want[2] = 0x00;
	want[3] = (old[3] & 0xF0) | code;
	want[4] = 0x0B;
}

/*
 * hs_spdif_out - writeDigitalOutMode: read the S/PDIF output registers 0x0D..0x11 and write
 * each one that differs from what @mode wants at @rate (hs_spdif_regs), or with @all every one
 * (the US-366's Windows driver). The official startStreaming does this right after the first
 * SET_CUR pair, and setDigitalOutMode with streaming suspended.
 */
static int hs_spdif_out(const struct ploytec_host_ops *ops, void *ctx, uint32_t rate, uint8_t mode, bool all)
{
	uint8_t old[PLOYTEC_SPDIF_REGS] = { 0 };
	uint8_t want[PLOYTEC_SPDIF_REGS];
	int i, ret;

	ret = ops->control(ctx, PLOYTEC_REQTYPE_VENDOR_IN, PLOYTEC_CMD_ESI_A,
			   PLOYTEC_SPDIF_REG_FIRST << 8, PLOYTEC_ESI_A_INDEX, old, sizeof(old));
	if (ret < 0)
		return ret;

	hs_spdif_regs(mode, rate, old, want);

	for (i = 0; i < PLOYTEC_SPDIF_REGS; i++) {
		if (old[i] == want[i] && !all)
			continue;
		ret = ops->control(ctx, PLOYTEC_REQTYPE_VENDOR_OUT, PLOYTEC_CMD_ESI_A,
				   (uint16_t)((PLOYTEC_SPDIF_REG_FIRST + i) << 8 | want[i]),
				   PLOYTEC_ESI_A_INDEX, 0, 0);
		if (ret < 0)
			return ret;
	}
	hs_log(ops, ctx, false, "S/PDIF out registers set for %u Hz (%s)", rate,
	       ozzy_spdif_out_mode_names[mode]);
	return 0;
}

/*
 * hs_esi_a_request - ESI 'A' write (sendEsuARequest), no data phase.
 */
static int hs_esi_a_request(const struct ploytec_host_ops *ops, void *ctx, uint16_t wvalue)
{
	int ret;

	ret = ops->control(ctx, PLOYTEC_REQTYPE_VENDOR_OUT, PLOYTEC_CMD_ESI_A,
			   wvalue, PLOYTEC_ESI_A_INDEX, 0, 0);
	if (ret < 0)
		hs_log(ops, ctx, true, "ESI 'A' request 0x%03X failed (ret=%d)", wvalue, ret);
	return ret;
}

/*
 * hs_esi_setup - The ESI U-series selector requests of the official configurationDone,
 * which runs before startStreaming sets the rate:
 *   - U168 XT only: 'A' 0x349
 *   - ESI input selector (updateAjInputSelector_Esu186) in place of hs_selector:
 *     read 'I' wIndex 0 (again after 20 ms while the lock bit is set), keep the
 *     PRESERVE_MASK bits, set the state of @esi_clock (STATE_A without the setting, the
 *     driver's default), send 'A' 0x349 for Internal, else 0x348, and write the byte back
 *     only if it changed, then wait 200 ms (the device re-clocks; the official driver reads
 *     the rate back next, as the handshake does)
 * The second 'A' request overrides the first, as in the official driver, which
 * runs the selector again after the U168 write.
 */
static int hs_esi_setup(const struct ploytec_host_ops *ops, void *ctx, uint32_t quirks,
			uint8_t esi_clock)
{
	uint8_t buf[1] = { 0 };
	uint8_t want, state = PLOYTEC_AJ_ESU_STATE_A;
	uint16_t a_request = PLOYTEC_ESI_A_BASE;
	int ret;

	if (esi_clock == OZZY_ESI_CLOCK_AUTO_SPDIF) {
		state = PLOYTEC_AJ_ESU_STATE_C;
	} else if (esi_clock == OZZY_ESI_CLOCK_INTERNAL) {
		state = PLOYTEC_AJ_ESU_STATE_B;
		a_request = PLOYTEC_ESI_A_U168;
	}

	if (quirks & OZZY_QUIRK_ESI_U168) {
		ret = hs_esi_a_request(ops, ctx, PLOYTEC_ESI_A_U168);
		if (ret < 0)
			return ret;
	}

	ret = hs_read_selector(ops, ctx, buf);
	if (ret < 0)
		return ret;

	want = (buf[0] & PLOYTEC_AJ_ESU_PRESERVE_MASK) | state;
	ret = hs_esi_a_request(ops, ctx, a_request);
	if (ret < 0)
		return ret;

	if (want != buf[0]) {
		ret = ops->control(ctx, PLOYTEC_REQTYPE_VENDOR_OUT, PLOYTEC_CMD_STATUS,
				   (uint16_t)(int16_t)(int8_t)want, PLOYTEC_REG_AJ_INPUT_SEL, 0, 0);
		if (ret < 0)
			return ret;
		ops->sleep_ms(ctx, 200);
	}
	hs_log(ops, ctx, false, "ESI selector: read 0x%02X, now 0x%02X", buf[0], want);
	return 0;
}

/*
 * hs_esi_cpld - The CPLD byte, 'I' wIndex 1, wValue 0xE7 (setEsuCpldByte(0)), late in
 * the official configurationDone, after the selectors (ESI U-series and ESU1808).
 */
static int hs_esi_cpld(const struct ploytec_host_ops *ops, void *ctx)
{
	int ret;

	ret = ops->control(ctx, PLOYTEC_REQTYPE_VENDOR_OUT, PLOYTEC_CMD_STATUS,
			   PLOYTEC_ESI_CPLD_BASE, PLOYTEC_REG_US3XX_CONFIG, 0, 0);
	if (ret >= 0)
		hs_log(ops, ctx, false, "ESI CPLD byte 0x%02X written", PLOYTEC_ESI_CPLD_BASE);
	return ret;
}

/*
 * hs_wm8776 - The codec registers from the WM8776 settings (ozzy_settings.h; NULL: their
 * defaults), as the official drivers write them at every stream start: R7, R21, R22 of codec
 * 0 (1/2), then of codec 1 (3/4). The defaults are Windows' WM8776SetDefault: R7 = 0x090,
 * R21 = 0x001 (Mic/Line) / 0x004 (Aux), R22 = 0x001 (playback, no direct monitoring).
 */
static int hs_wm8776(const struct ploytec_host_ops *ops, void *ctx, const struct ozzy_settings *settings)
{
	static const struct { uint16_t index; uint8_t reg; } where[6] = {
		{ PLOYTEC_WM8776_INDEX_12, PLOYTEC_WM8776_R7_DAC_MIX },
		{ PLOYTEC_WM8776_INDEX_12, PLOYTEC_WM8776_R21_ADC_MUX },
		{ PLOYTEC_WM8776_INDEX_12, PLOYTEC_WM8776_R22_OUT_MUX },
		{ PLOYTEC_WM8776_INDEX_34, PLOYTEC_WM8776_R7_DAC_MIX },
		{ PLOYTEC_WM8776_INDEX_34, PLOYTEC_WM8776_R21_ADC_MUX },
		{ PLOYTEC_WM8776_INDEX_34, PLOYTEC_WM8776_R22_OUT_MUX },
	};
	static const uint16_t in12[OZZY_NUM_WM_IN12] = {
		PLOYTEC_WM8776_AIN1, PLOYTEC_WM8776_AIN2, PLOYTEC_WM8776_AIN3, PLOYTEC_WM8776_AIN4,
		PLOYTEC_WM8776_AIN5, PLOYTEC_WM8776_ADC_MUTE };
	static const uint16_t in34[OZZY_NUM_WM_IN34] = {
		PLOYTEC_WM8776_AIN2, PLOYTEC_WM8776_AIN3, PLOYTEC_WM8776_AIN4, PLOYTEC_WM8776_AIN5,
		PLOYTEC_WM8776_ADC_MUTE };
	static const uint16_t direct12[OZZY_NUM_WM_DIRECT] = {
		0, PLOYTEC_WM8776_OUT_BYPASS, PLOYTEC_WM8776_OUT_BYPASS | PLOYTEC_WM8776_OUT_AUX };
	struct ozzy_settings defaults;
	uint16_t value[6];
	const uint8_t *v;
	unsigned int i;
	int ret;

	if (!settings) {
		ozzy_settings_defaults(&defaults);
		settings = &defaults;
	}
	v = settings->value;

	value[0] = v[OZZY_SETTING_WM_MONO_12] ? PLOYTEC_WM8776_MIX_MONO : PLOYTEC_WM8776_MIX_STEREO;
	value[1] = in12[v[OZZY_SETTING_WM_INPUT_12] % OZZY_NUM_WM_IN12];
	value[2] = (v[OZZY_SETTING_WM_PLAYBACK_12] ? PLOYTEC_WM8776_OUT_DAC : 0) |
		   direct12[v[OZZY_SETTING_WM_DIRECT_12] % OZZY_NUM_WM_DIRECT];
	value[3] = v[OZZY_SETTING_WM_MONO_34] ? PLOYTEC_WM8776_MIX_MONO : PLOYTEC_WM8776_MIX_STEREO;
	value[4] = in34[v[OZZY_SETTING_WM_INPUT_34] % OZZY_NUM_WM_IN34];
	value[5] = (v[OZZY_SETTING_WM_PLAYBACK_34] ? PLOYTEC_WM8776_OUT_DAC : 0) |
		   (v[OZZY_SETTING_WM_MODULE_34] ? PLOYTEC_WM8776_OUT_AUX : 0) |
		   (v[OZZY_SETTING_WM_DIRECT_34] ? PLOYTEC_WM8776_OUT_BYPASS : 0);

	for (i = 0; i < 6; i++) {
		ret = ops->control(ctx, PLOYTEC_REQTYPE_VENDOR_OUT, PLOYTEC_CMD_ESI_A,
				   (uint16_t)(where[i].reg << 9 | (value[i] & 0x1FF)),
				   where[i].index, 0, 0);
		if (ret < 0) {
			hs_log(ops, ctx, true, "WM8776 write 0x%04X R%u failed (ret=%d)",
			       where[i].index, where[i].reg, ret);
			return ret;
		}
	}
	hs_log(ops, ctx, false,
	       "WM8776: 1/2 R7=0x%03X R21=0x%03X R22=0x%03X, 3/4 R7=0x%03X R21=0x%03X R22=0x%03X",
	       value[0], value[1], value[2], value[3], value[4], value[5]);
	return 0;
}

/*
 * hs_clear_pcm_halt - Reset both PCM endpoints before streaming starts.
 * The A&H Windows driver does this after the status confirm (abort + clear
 * ENDPOINT_HALT on EP 0x86, then EP 0x05), seen in captures of the Xone:DB2 and
 * Xone:4D. Without it the 4D never starts streaming on Linux (#75).
 */
static int hs_clear_pcm_halt(const struct ploytec_host_ops *ops, void *ctx)
{
	int ret;

	ops->sleep_ms(ctx, 500);
	ret = ops->clear_halt(ctx, PLOYTEC_EP_ADDR_PCM_IN);
	if (ret < 0) {
		hs_log(ops, ctx, true, "clear halt on PCM in failed (ret=%d)", ret);
		return ret;
	}
	ret = ops->clear_halt(ctx, PLOYTEC_EP_ADDR_PCM_OUT);
	if (ret < 0)
		hs_log(ops, ctx, true, "clear halt on PCM out failed (ret=%d)", ret);
	return ret;
}

/* Positional: the macOS kext compiles this file as C++11 */
const struct ploytec_rate_endpoints ploytec_xone_rate_endpoints = { PLOYTEC_EP_RATE_IN, PLOYTEC_EP_RATE_OUT };
const struct ploytec_rate_endpoints ploytec_isoc_rate_endpoints = { PLOYTEC_EP_RATE_IN, PLOYTEC_ISOC_EP_RATE_OUT };

int ploytec_handshake(const struct ploytec_host_ops *ops, void *ctx, uint32_t rate,
		      uint32_t quirks, const struct ozzy_settings *settings,
		      struct ploytec_handshake_info *info)
{
	return ploytec_handshake_eps(ops, ctx, rate, &ploytec_xone_rate_endpoints, quirks,
				     settings, info);
}

int ploytec_handshake_eps(const struct ploytec_host_ops *ops, void *ctx, uint32_t rate,
			  const struct ploytec_rate_endpoints *eps, uint32_t quirks,
			  const struct ozzy_settings *settings,
			  struct ploytec_handshake_info *info)
{
	struct ploytec_handshake_info local;
	uint8_t clock_source = OZZY_CLOCK_AUTOMATIC;
	uint8_t spdif_mode = OZZY_SPDIF_OUT_CONSUMER;
	uint8_t esi_clock = OZZY_ESI_CLOCK_AUTO_ANALOG;
	uint32_t verify_rate = 0;
	int step = 0;
	int ret = 0;

	if (!info)
		info = &local;
	info->clock.locked = false;
	info->clock.lock_rate = 0;
	if (settings && ozzy_has_setting(quirks, OZZY_SETTING_CLOCK_SOURCE))
		clock_source = settings->value[OZZY_SETTING_CLOCK_SOURCE];
	if (settings && ozzy_has_setting(quirks, OZZY_SETTING_SPDIF_OUT_MODE))
		spdif_mode = settings->value[OZZY_SETTING_SPDIF_OUT_MODE];
	if (settings && ozzy_has_setting(quirks, OZZY_SETTING_ESI_CLOCK))
		esi_clock = settings->value[OZZY_SETTING_ESI_CLOCK];

	hs_log(ops, ctx, false, "--- begin handshake sequence ---");

	hs_log(ops, ctx, false, "[%d/7] reading firmware version...", ++step);
	ret = hs_read_firmware(ops, ctx, &info->firmware);
	if (ret < 0)
		goto err;

	/* The official driver reads the firmware first (onServiceStart), then waits in configurationDone */
	if (quirks & OZZY_QUIRK_WAIT_1000MS)
		ops->sleep_ms(ctx, 1000);
	else if (quirks & OZZY_QUIRK_WAIT_200MS)
		ops->sleep_ms(ctx, 200);
	else if (quirks & OZZY_QUIRK_WAIT_100MS)
		ops->sleep_ms(ctx, 100);

	hs_log(ops, ctx, false, "[%d/7] reading hardware status...", ++step);
	ret = hs_read_status(ops, ctx, &info->status);
	if (ret < 0)
		goto err;

	hs_log(ops, ctx, false, "[%d/7] reading current sample rate...", ++step);
	ret = hs_read_rate(ops, ctx, &info->boot_rate);
	if (ret < 0)
		goto err;

	/* configurationDone: the input selector, then the digital output selector */
	if (quirks & OZZY_QUIRK_ESI) {
		hs_log(ops, ctx, false, "ESI selector and 'A' request...");
		ret = hs_esi_setup(ops, ctx, quirks, esi_clock);
	} else if (!(quirks & OZZY_QUIRK_NO_AJ_SELECTOR)) {
		ret = hs_selector(ops, ctx, quirks, clock_source, &info->clock);
	}
	if (ret < 0)
		goto err;
	/* Locked to S/PDIF: the official driver adopts the lock rate and offers only it */
	if (info->clock.locked && info->clock.lock_rate != rate) {
		hs_log(ops, ctx, false, "following the S/PDIF lock: %u Hz instead of %u Hz",
		       info->clock.lock_rate, rate);
		rate = info->clock.lock_rate;
	}
	info->rate = rate;
	if (quirks & OZZY_QUIRK_DIGITAL_OUT_SEL) {
		ret = hs_digital_out_sel(ops, ctx);
		if (ret < 0)
			goto err;
	}
	if (quirks & OZZY_QUIRK_ESI_CPLD) {
		ret = hs_esi_cpld(ops, ctx);
		if (ret < 0)
			goto err;
	}
	if (quirks & OZZY_QUIRK_WM8776) {
		ret = hs_wm8776(ops, ctx, settings);
		if (ret < 0)
			goto err;
	}

	hs_log(ops, ctx, false, "[%d/7] setting sample rate to %u Hz...", ++step, rate);
	ret = hs_set_rate(ops, ctx, rate, eps);
	if (ret < 0)
		goto err;

	if (quirks & OZZY_QUIRK_SPDIF_OUT) {
		ret = hs_spdif_out(ops, ctx, rate, spdif_mode, false);
		if (ret < 0)
			goto err;
	}

	/* The official driver reads the rate back and waits 50 ms (bulkAudioRun) */
	hs_log(ops, ctx, false, "[%d/7] verifying sample rate...", ++step);
	ret = hs_read_rate(ops, ctx, &verify_rate);
	if (ret < 0)
		goto err;
	if (verify_rate != rate) {
		hs_log(ops, ctx, true, "device runs at %u Hz instead of %u Hz", verify_rate, rate);
		ret = -EINVAL;
		goto err;
	}
	ops->sleep_ms(ctx, 50);

	hs_log(ops, ctx, false, "[%d/7] reading hardware status...", ++step);
	ret = hs_read_status(ops, ctx, &info->status);
	if (ret < 0)
		goto err;

	hs_log(ops, ctx, false, "[%d/7] confirming device status...", ++step);
	ret = hs_confirm_status(ops, ctx);
	if (ret < 0)
		goto err;

	if (ops->clear_halt) {
		ret = hs_clear_pcm_halt(ops, ctx);
		if (ret < 0)
			goto err;
	}

	hs_log(ops, ctx, false, "--- handshake complete, device ready ---");
	return 0;

err:
	hs_log(ops, ctx, true, "handshake failed at step %d (ret=%d)", step, ret);
	return ret;
}

/* --- Tascam US-322 / US-366 (US3XX) --- */

const struct ploytec_rate_endpoints ploytec_us3xx_rate_endpoints = { PLOYTEC_US3XX_EP_PCM_IN, PLOYTEC_US3XX_EP_PCM_OUT };

/*
 * What Tascam's Windows driver 1.04 sent a US-366 (firmware 1.03) at its first start, at 48 kHz
 * (.claude/re/tascam_us366.md): the 'M' mixer / routing table (Q15 gains: 0x7FFF, 0x4000,
 * 0x3E8B; byte 56 the output routing) and the 'B' reverb coefficients. The official kext keeps
 * a 'B' block per rate, but the Windows driver sent this same block at 44.1, 48, 88.2 and 96 kHz
 * (d-hey's second capture). Sent as captured; what most values do is open.
 */
static const uint8_t us366_mixer[PLOYTEC_US3XX_MIXER_SIZE] = {
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x7f, 0xff, 0x7f, 0xff, 0x40, 0x00, 0x40, 0x00, 0x3e, 0x8b, 0x3e, 0x8b, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x24, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static const uint8_t us366_reverb[256] = {
	0x7f, 0xff, 0x7f, 0xff, 0x7f, 0xff, 0x7f, 0xff, 0x0c, 0x30, 0x1b, 0x36, 0x1b, 0x00, 0x18, 0x00,
	0x27, 0x8c, 0x13, 0x80, 0x0c, 0x30, 0x1b, 0x10, 0x1b, 0x00, 0x18, 0x00, 0x27, 0xbe, 0x13, 0x80,
	0x16, 0xed, 0xac, 0x78, 0xd6, 0x0c, 0x18, 0x9f, 0x13, 0x23, 0x35, 0x54, 0x3b, 0x42, 0x84, 0x8a,
	0xe4, 0x94, 0x8c, 0xab, 0xff, 0x00, 0x17, 0xc8, 0xff, 0x00, 0x5e, 0x88, 0x63, 0xe7, 0x40, 0x00,
	0xff, 0x00, 0x8b, 0x40, 0x66, 0x73, 0x40, 0x00, 0xff, 0x00, 0xb3, 0x66, 0x67, 0x77, 0x40, 0x00,
	0xff, 0x00, 0xd9, 0xc2, 0x60, 0x00, 0x80, 0x42, 0x6b, 0x02, 0x40, 0x00, 0x6d, 0x5d, 0x40, 0x00,
	0x71, 0x38, 0x40, 0x00, 0x9c, 0x94, 0xb2, 0xa4, 0x59, 0x5b, 0x59, 0x5b, 0xbc, 0x32, 0xc8, 0x78,
	0x59, 0x5b, 0x59, 0x5b, 0xcf, 0x2a, 0xd7, 0x52, 0x01, 0xd4, 0x95, 0xe0, 0x03, 0xa9, 0x2b, 0xbf,
	0x01, 0xd4, 0x95, 0xe0, 0x27, 0x01, 0x0f, 0x2f, 0xf1, 0xac, 0x99, 0x48, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1a, 0x0f, 0x48, 0x20, 0xd1, 0xc8, 0xbf, 0x80,
	0x28, 0x74, 0xfe, 0x40, 0x33, 0xdb, 0x58, 0x80, 0xeb, 0xd1, 0xb4, 0x00, 0x07, 0x18, 0xa5, 0x08,
	0x21, 0x76, 0x0a, 0xc0, 0xc5, 0xd9, 0x30, 0x40, 0x19, 0x8a, 0xf2, 0x40, 0x3a, 0x26, 0xcf, 0xc0,
	0xe4, 0xff, 0x03, 0x00, 0x60, 0x00, 0x00, 0x00, 0x1a, 0x0f, 0x48, 0x20, 0xd1, 0xc8, 0xbf, 0x80,
	0x28, 0x74, 0xfe, 0x40, 0x33, 0xdb, 0x58, 0x80, 0xeb, 0xd1, 0xb4, 0x00, 0x54, 0x72, 0xd1, 0x4e,
	0x21, 0x76, 0x0a, 0xc0, 0xc5, 0xd9, 0x30, 0x40, 0x19, 0x8a, 0xf2, 0x40, 0x3a, 0x26, 0xcf, 0xc0,
	0xe4, 0xff, 0x03, 0x00, 0x0e, 0xc6, 0x76, 0x8d, 0x0e, 0xc6, 0x76, 0x8d, 0x00, 0x00, 0x00, 0x00,
};

/* 'I' write, no data phase */
static int hs_write_i(const struct ploytec_host_ops *ops, void *ctx, uint16_t index, uint8_t value)
{
	return ops->control(ctx, PLOYTEC_REQTYPE_VENDOR_OUT, PLOYTEC_CMD_STATUS, value, index, 0, 0);
}

/* A vendor OUT block, wValue and wIndex 0 ('M', 'B'); @data is copied by the platform if needed */
static int hs_write_block(const struct ploytec_host_ops *ops, void *ctx, uint8_t request, const uint8_t *data,
			  uint16_t length)
{
	uint8_t buf[PLOYTEC_US3XX_REVERB_SIZE];
	uint16_t i;

	for (i = 0; i < length && i < sizeof(buf); i++)
		buf[i] = data[i];
	return ops->control(ctx, PLOYTEC_REQTYPE_VENDOR_OUT, request, 0, 0, buf, length);
}

int ploytec_us3xx_read_config(const struct ploytec_host_ops *ops, void *ctx, uint8_t *config)
{
	return ops->control(ctx, PLOYTEC_REQTYPE_VENDOR_IN, PLOYTEC_CMD_STATUS, 0, PLOYTEC_REG_US3XX_CONFIG,
			    config, 1);
}

void ploytec_us366_mixer_block(uint8_t block[PLOYTEC_US3XX_MIXER_SIZE], uint8_t config, uint8_t routing)
{
	unsigned int i;

	for (i = 0; i < PLOYTEC_US3XX_MIXER_SIZE; i++)
		block[i] = us366_mixer[i];
	if (config & PLOYTEC_US3XX_MIXER_WIDTH_BIT) {
		block[56] = routing;
	} else {
		/* Digital in: the S/PDIF inputs into the mixer at 0x5A80 (inferred), byte 56 0x34 */
		block[8] = block[26] = 0x5A;
		block[9] = block[27] = 0x80;
		block[56] = 0x34;
	}
}

int ploytec_us3xx_handshake(const struct ploytec_host_ops *ops, void *ctx, uint32_t rate,
			    const uint8_t *mixer, bool reverb, struct ploytec_us3xx_info *info)
{
	const struct ploytec_rate_endpoints *eps = &ploytec_us3xx_rate_endpoints;
	uint8_t want;
	int step = 0;
	int ret;

	hs_log(ops, ctx, false, "--- begin US3XX handshake ---");

	hs_log(ops, ctx, false, "[%d/6] reading firmware version...", ++step);
	ret = hs_read_firmware(ops, ctx, &info->firmware);
	if (ret < 0)
		goto err;

	/* The channel config (mixer mode), then the selector with its bits 3-4 */
	hs_log(ops, ctx, false, "[%d/6] reading the channel config and the selector...", ++step);
	ret = ploytec_us3xx_read_config(ops, ctx, &info->config);
	if (ret < 0)
		goto err;
	ret = hs_read_status(ops, ctx, &info->selector);
	if (ret < 0)
		goto err;
	want = ploytec_us3xx_selector(info->selector, info->config);
	hs_log(ops, ctx, false, "channel config 0x%02X, selector 0x%02X%s", info->config, info->selector,
	       want != info->selector ? ", writing it with the config's bits 3-4" : "");
	if (want != info->selector) {
		ret = hs_write_i(ops, ctx, PLOYTEC_REG_AJ_INPUT_SEL, want);
		if (ret < 0)
			goto err;
	}

	hs_log(ops, ctx, false, "[%d/6] reading current sample rate...", ++step);
	ret = hs_read_rate(ops, ctx, &info->boot_rate);
	if (ret < 0)
		goto err;

	/* Three SET_CUR pairs (each request takes the device ~54 ms), the mixer blocks after the
	 * first, the S/PDIF channel status after the second, as the Windows driver does */
	hs_log(ops, ctx, false, "[%d/6] setting sample rate to %u Hz...", ++step, rate);
	ret = hs_set_rate(ops, ctx, rate, eps);
	if (ret < 0)
		goto err;

	if (mixer || reverb) {
		hs_log(ops, ctx, false, "[%d/6]%s%s...", ++step, mixer ? " mixer table" : "",
		       reverb ? " reverb coefficients" : "");
		if (mixer) {
			ret = hs_write_block(ops, ctx, PLOYTEC_CMD_MIXER, mixer, PLOYTEC_US3XX_MIXER_SIZE);
			if (ret < 0)
				goto err;
		}
		if (reverb) {
			ret = hs_write_block(ops, ctx, PLOYTEC_CMD_REVERB, us366_reverb, sizeof(us366_reverb));
			if (ret < 0)
				goto err;
		}
	} else {
		++step;
	}
	ret = hs_set_rate(ops, ctx, rate, eps);
	if (ret < 0)
		goto err;

	hs_log(ops, ctx, false, "[%d/6] S/PDIF out...", ++step);
	ret = hs_spdif_out(ops, ctx, rate, OZZY_SPDIF_OUT_CONSUMER, true);
	if (ret < 0)
		goto err;
	ret = hs_set_rate(ops, ctx, rate, eps);
	if (ret < 0)
		goto err;

	info->rate = rate;
	hs_log(ops, ctx, false, "--- US3XX handshake complete ---");
	return 0;

err:
	hs_log(ops, ctx, true, "US3XX handshake failed at step %d (ret=%d)", step, ret);
	return ret;
}

/* --- Tascam US-1200 (US3XX family, host-picked mixer mode) --- */

static const uint8_t us1200_mixer[PLOYTEC_US3XX_MIXER_SIZE] = {
	0x2d, 0x41, 0x2d, 0x41, 0x2d, 0x41, 0x2d, 0x41, 0x2d, 0x41, 0x2d, 0x41, 0x00, 0x00, 0x00, 0x00,
	0x2d, 0x41, 0x2d, 0x41, 0x2d, 0x41, 0x2d, 0x41, 0x2d, 0x41, 0x2d, 0x41, 0x00, 0x00, 0x00, 0x00,
	0x7f, 0xff, 0x7f, 0xff, 0x10, 0x40, 0x10, 0x40, 0x40, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x35, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

void ploytec_us1200_mixer_block(uint8_t block[PLOYTEC_US3XX_MIXER_SIZE])
{
	unsigned int i;

	for (i = 0; i < PLOYTEC_US3XX_MIXER_SIZE; i++)
		block[i] = us1200_mixer[i];
}

int ploytec_us1200_handshake(const struct ploytec_host_ops *ops, void *ctx, uint32_t rate,
			     const uint8_t *mixer, struct ploytec_us3xx_info *info)
{
	const struct ploytec_rate_endpoints *eps = &ploytec_us3xx_rate_endpoints;
	uint8_t want;
	int step = 0;
	int ret;

	hs_log(ops, ctx, false, "--- begin US-1200 handshake ---");

	hs_log(ops, ctx, false, "[%d/5] reading firmware version...", ++step);
	ret = hs_read_firmware(ops, ctx, &info->firmware);
	if (ret < 0)
		goto err;

	hs_log(ops, ctx, false, "[%d/5] reading the channel config and the selector...", ++step);
	ret = ploytec_us3xx_read_config(ops, ctx, &info->config);
	if (ret < 0)
		goto err;
	ret = hs_read_status(ops, ctx, &info->selector);
	if (ret < 0)
		goto err;
	want = ploytec_us1200_selector(info->selector);
	hs_log(ops, ctx, false, "channel config 0x%02X, selector 0x%02X%s", info->config, info->selector,
	       want != info->selector ? ", writing it for Multitrack" : "");
	if (want != info->selector) {
		ret = hs_write_i(ops, ctx, PLOYTEC_REG_AJ_INPUT_SEL, want);
		if (ret < 0)
			goto err;
	}

	hs_log(ops, ctx, false, "[%d/5] reading current sample rate...", ++step);
	ret = hs_read_rate(ops, ctx, &info->boot_rate);
	if (ret < 0)
		goto err;

	/* The level before the rate, as the Windows driver does at every start */
	ret = ops->control(ctx, PLOYTEC_REQTYPE_VENDOR_OUT, PLOYTEC_CMD_US1200_LEVEL, PLOYTEC_US1200_LEVEL_FULL,
			   PLOYTEC_US1200_LEVEL_MULTITRACK, 0, 0);
	if (ret < 0)
		goto err;

	hs_log(ops, ctx, false, "[%d/5] setting sample rate to %u Hz...", ++step, rate);
	ret = hs_set_rate(ops, ctx, rate, eps);
	if (ret < 0)
		goto err;

	hs_log(ops, ctx, false, "[%d/5]%s", ++step, mixer ? " mixer table..." : " (mixer table unchanged)");
	if (mixer) {
		ret = hs_write_block(ops, ctx, PLOYTEC_CMD_MIXER, mixer, PLOYTEC_US3XX_MIXER_SIZE);
		if (ret < 0)
			goto err;
	}

	info->rate = rate;
	hs_log(ops, ctx, false, "--- US-1200 handshake complete ---");
	return 0;

err:
	hs_log(ops, ctx, true, "US-1200 handshake failed at step %d (ret=%d)", step, ret);
	return ret;
}
