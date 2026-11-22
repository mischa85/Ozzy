/* SPDX-License-Identifier: MIT */
/*
 * Ploytec Vendor Handshake
 *
 * The control-transfer sequence that arms a Ploytec device for streaming.
 * The sequence lives here once; each platform only supplies the host
 * services in struct ploytec_host_ops (control transfers, sleeping, logging).
 *
 * Used by both Linux (kernel module) and macOS (kext) drivers.
 *
 * Copyright (C) 2024 Marcel Bierling <marcel@hackerman.art>
 */

#ifndef OZZY_PLOYTEC_HANDSHAKE_H
#define OZZY_PLOYTEC_HANDSHAKE_H

#if defined(__KERNEL__) && defined(__linux__)
#include <linux/types.h>
#include <linux/stdarg.h>
#else
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#endif

#include "ploytec_protocol.h"
#include "../../ozzy_quirks.h"
#include "../../ozzy_settings.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * struct ploytec_host_ops - Platform services used by ploytec_handshake().
 * @control:    EP0 control transfer. @data may live on the caller's stack, so
 *              copy it if the platform needs DMA-safe memory. Returns >= 0 on
 *              success, negative errno on failure.
 * @clear_halt: clear ENDPOINT_HALT on @endpoint (address incl. direction bit).
 *              NULL skips the step.
 * @sleep_ms:   sleep for @ms milliseconds.
 * @vlog:       log one line (no trailing newline in @fmt). @error marks failures.
 */
struct ploytec_host_ops {
	int  (*control)(void *ctx, uint8_t request_type, uint8_t request,
			uint16_t value, uint16_t index, void *data, uint16_t length);
	int  (*clear_halt)(void *ctx, uint8_t endpoint);
	void (*sleep_ms)(void *ctx, unsigned int ms);
	void (*vlog)(void *ctx, bool error, const char *fmt, va_list args);
};

/*
 * struct ploytec_handshake_info - What the device reported during the handshake.
 */
struct ploytec_handshake_info {
	struct ploytec_firmware_version firmware;
	uint32_t boot_rate;  /* rate before SET_CUR (the DB2 boots at 44100) */
	uint32_t rate;       /* rate the device was set to: the requested one, or the S/PDIF lock rate */
	uint8_t status;      /* AJ input selector byte as read before the confirm write */
	struct ozzy_clock_status clock;  /* digital lock (clock source Automatic, DIGITAL_IN devices) */
};

/*
 * struct ploytec_rate_endpoints - wIndex of the two UAC1 SET_CUR rate requests:
 * the PCM IN and PCM OUT endpoint addresses. The official driver sends them to
 * whichever pipes it streams on (PGDevice::startStreaming).
 */
struct ploytec_rate_endpoints {
	uint16_t pcm_in;
	uint16_t pcm_out;
};

extern const struct ploytec_rate_endpoints ploytec_xone_rate_endpoints;  /* 0x86, 0x05 */
extern const struct ploytec_rate_endpoints ploytec_isoc_rate_endpoints;  /* 0x86, 0x02 */

/*
 * ploytec_handshake - Arm a Xone (bulk/interrupt out) device for streaming at @rate Hz.
 * @quirks: the device's enum ozzy_quirk bits (the handshake uses the ones that add,
 * replace or skip setup requests: NO_AJ_SELECTOR, ESI, ESI_U168, ESI_CPLD, WAIT_200MS,
 * WAIT_100MS, AJ_BIT0, SPDIF_OUT, DIGITAL_OUT_SEL, DIGITAL_IN).
 * @settings: the user's settings (NULL: the defaults). Only the ones the device has
 * (ozzy_has_setting) are sent. On DIGITAL_IN devices with the Automatic clock source
 * (the default) and locked to S/PDIF, the handshake sets the lock rate instead of @rate,
 * as the official driver does; info->rate says which. @info may be NULL. Returns 0 on success, negative errno on failure.
 */
int ploytec_handshake(const struct ploytec_host_ops *ops, void *ctx, uint32_t rate,
		      uint32_t quirks, const struct ozzy_settings *settings,
		      struct ploytec_handshake_info *info);

/*
 * ploytec_handshake_eps - The same sequence with the rate requests sent to @eps.
 * Bulk in / isoc out devices (Akai EIE Pro) use ploytec_isoc_rate_endpoints and
 * no clear_halt (the official driver doesn't clear halts, and the Xone endpoints
 * it would hit are not the EIE's PCM pipes).
 */
int ploytec_handshake_eps(const struct ploytec_host_ops *ops, void *ctx, uint32_t rate,
			  const struct ploytec_rate_endpoints *eps, uint32_t quirks,
			  const struct ozzy_settings *settings,
			  struct ploytec_handshake_info *info);

/*
 * struct ploytec_us3xx_info - What ploytec_us3xx_handshake() read.
 * @config:    'I' wIndex 1, the channel config (mixer mode: ploytec_us366_channels)
 * @selector:  'I' wIndex 0 as read, before bits 3-4 of @config went in
 * @boot_rate: the rate before SET_CUR; @rate the one set
 */
struct ploytec_us3xx_info {
	struct ploytec_firmware_version firmware;
	uint8_t config;
	uint8_t selector;
	uint32_t boot_rate;
	uint32_t rate;
};

extern const struct ploytec_rate_endpoints ploytec_us3xx_rate_endpoints;  /* 0x81, 0x02 */

/*
 * ploytec_us3xx_read_config - 'I' wIndex 1 into @config: on the US-366 the front panel's switch
 * state, which sets its channels (ploytec_us366_channels). Returns 0 or a negative errno.
 */
int ploytec_us3xx_read_config(const struct ploytec_host_ops *ops, void *ctx, uint8_t *config);

/*
 * ploytec_us366_mixer_block - The 'M' block for the US-366 in mode @config ('I' wIndex 1), as
 * Tascam's Windows driver sent it in d-hey's captures: with the digital I/O on out, byte 56 is
 * @routing (ploytec_us366_routing); on in, Tascam's block as captured (bytes 8-9 and 26-27
 * 0x5A80, byte 56 0x34), as what its routing fields mean with four outputs is open.
 */
void ploytec_us366_mixer_block(uint8_t block[PLOYTEC_US3XX_MIXER_SIZE], uint8_t config, uint8_t routing);

/*
 * ploytec_us366_routing - 'M' byte 56 from the three outputs' sources (enum ozzy_us366_source:
 * mixer, PCM 1-2, 3-4, 5-6): bits 0-1 line out 1-2, bits 2-3 the digital out, bits 4-5 line out
 * 3-4 (inferred from Tascam's panel in d-hey's second capture; Tascam's default 0x24).
 */
static inline uint8_t ploytec_us366_routing(uint8_t line_12, uint8_t digital, uint8_t line_34)
{
	return (uint8_t)((line_12 & 3) | (digital & 3) << 2 | (line_34 & 3) << 4);
}

/*
 * ploytec_us3xx_handshake - Arm a Tascam US-366 for streaming at @rate Hz, as Tascam's Windows
 * driver did in d-hey's captures (.claude/re/tascam_us366.md): 'V'; 'I' wIndex 1 and 0, the
 * selector written with the channel config's bits 3-4; GET_CUR; three SET_CUR pairs to 0x81 and
 * 0x02, with the 'M' block @mixer (NULL: none) and, with @reverb (the first start after the
 * device came), the 'B' block after the first, and the S/PDIF channel status (consumer) after
 * the second. No rate read-back: the Windows driver doesn't read it. Returns 0 or a negative
 * errno.
 */
int ploytec_us3xx_handshake(const struct ploytec_host_ops *ops, void *ctx, uint32_t rate,
			    const uint8_t *mixer, bool reverb, struct ploytec_us3xx_info *info);

/*
 * ploytec_us1200_mixer_block - The 'M' block Tascam's Windows driver sent a US-1200 at a start
 * in Multitrack mode (nickp405's capture, .claude/re/tascam_us366.md): Q15 input gains, levels,
 * byte 56 0x35. Sent as captured; what most values do is open.
 */
void ploytec_us1200_mixer_block(uint8_t block[PLOYTEC_US3XX_MIXER_SIZE]);

/*
 * ploytec_us1200_handshake - Arm a Tascam US-1200 for streaming at @rate Hz in Multitrack mode,
 * as Tascam's Windows driver restarted it in nickp405's capture: 'V'; 'I' wIndex 1 and 0, the
 * selector written with bits 3-4 clear (ploytec_us1200_selector); GET_CUR; 'T' full level;
 * one SET_CUR pair to 0x81 and 0x02; the 'M' block @mixer (NULL: none). No 'B' (the capture
 * sent it only from the effects panel) and no S/PDIF (the US-1200 has none). @info->selector is
 * the byte read. Returns 0 or a negative errno.
 */
int ploytec_us1200_handshake(const struct ploytec_host_ops *ops, void *ctx, uint32_t rate,
			     const uint8_t *mixer, struct ploytec_us3xx_info *info);

#ifdef __cplusplus
}
#endif

#endif /* OZZY_PLOYTEC_HANDSHAKE_H */
