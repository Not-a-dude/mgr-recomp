/* Bounded, allocation-free CRI ADX profile decoder. No Wine/game ABI. */
#ifndef MGR_CRI_ADX_H
#define MGR_CRI_ADX_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define MGR_ADX_MAX_CHANNELS 6
#define MGR_ADX_MAX_GROUPS 2048
/* Supported profile: encoding3, 18-byte blocks, 4-bit residuals, ADXv3/v4,
 * unencrypted, 48000Hz / 500Hz cutoff. Coefficients are pinned integer values;
 * no host floating-point/libm behavior affects output. */
enum mgr_adx_status {
    MGR_ADX_OK=0, MGR_ADX_END=1, MGR_ADX_BAD_HEADER=-1,
    MGR_ADX_UNSUPPORTED=-2, MGR_ADX_TRUNCATED=-3,
    MGR_ADX_OUTPUT_SMALL=-4, MGR_ADX_BAD_BLOCK=-5
};
struct mgr_adx_state {
    uint32_t channels, sample_rate, total_frames, header_size;
    uint64_t decoded_frames;
    int32_t history[MGR_ADX_MAX_CHANNELS][2];
};
/* Input must contain the complete header; output state changes only on success. */
int mgr_adx_open(struct mgr_adx_state *state, const uint8_t *header, size_t bytes);
/* Input contains complete groups of one18-byte block per channel, channel0
 * first. Output is native-endian signed16-bit PCM, sample-major interleaved.
 * Invalid/truncated/output-small calls modify neither state nor output.
 * End marker (high bit in its first scale) produces END with no output.
 * Last group's padding samples are trimmed to the header's total frame count.
 * Up to2048groups/call; caller owns input/output memory and queue/timing. */
int mgr_adx_decode(struct mgr_adx_state *state, const uint8_t *input, size_t bytes,
                   int16_t *pcm, size_t pcm_samples, size_t *frames_written);
#ifdef __cplusplus
}
#endif
#endif
