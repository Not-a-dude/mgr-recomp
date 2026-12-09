#include "adx.h"
#include <limits.h>
#include <string.h>

static uint32_t be16(const uint8_t *p) { return ((uint32_t)p[0]<<8)|p[1]; }
static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3];
}
int mgr_adx_open(struct mgr_adx_state *state, const uint8_t *header, size_t bytes) {
    struct mgr_adx_state value;
    uint32_t size;
    if (!state || !header || bytes<20) return MGR_ADX_TRUNCATED;
    if (be16(header)!=0x8000) return MGR_ADX_BAD_HEADER;
    size=be16(header+2)+4;
    if (size<24) return MGR_ADX_BAD_HEADER;
    if (size>bytes) return MGR_ADX_TRUNCATED;
    if (memcmp(header+size-6,"(c)CRI",6)) return MGR_ADX_BAD_HEADER;
    if (header[4]!=3 || header[5]!=18 || header[6]!=4 ||
        (header[18]!=3 && header[18]!=4) || header[19]!=0 ||
        be32(header+8)!=48000 || be16(header+16)!=500)
        return MGR_ADX_UNSUPPORTED;
    if (header[7]<1 || header[7]>MGR_ADX_MAX_CHANNELS || !be32(header+12))
        return MGR_ADX_BAD_HEADER;
    memset(&value,0,sizeof(value));
    value.channels=header[7];value.sample_rate=be32(header+8);
    value.total_frames=be32(header+12);value.header_size=size;
    *state=value;
    return MGR_ADX_OK;
}
/* C does not define right-shift of negative signed integers portably. Use
 * explicit floor division to retain the ADX fixed-point predictor semantics. */
static int64_t floor4096(int64_t value) {
    return value>=0 ? value/4096 : -((-value+4095)/4096);
}
int mgr_adx_decode(struct mgr_adx_state *state, const uint8_t *input, size_t bytes,
                   int16_t *pcm, size_t pcm_samples, size_t *frames_written) {
    struct mgr_adx_state next;
    size_t group_bytes,groups,frames,group,ch,sample;
    uint64_t remaining;
    if (frames_written) *frames_written=0;
    if (!state || !input || !frames_written || !state->channels ||
        state->channels>MGR_ADX_MAX_CHANNELS || state->sample_rate!=48000 ||
        state->decoded_frames>state->total_frames)
        return MGR_ADX_BAD_HEADER;
    if (bytes>=2 && (be16(input)&0x8000)) return MGR_ADX_END;
    group_bytes=18*state->channels;
    if (!bytes || bytes%group_bytes) return MGR_ADX_TRUNCATED;
    groups=bytes/group_bytes;
    if (groups>MGR_ADX_MAX_GROUPS) return MGR_ADX_UNSUPPORTED;
    remaining=state->total_frames-state->decoded_frames;
    if (!remaining) return MGR_ADX_END;
    frames=groups*32;
    if (frames>remaining) frames=(size_t)remaining;
    if (!pcm || pcm_samples/ state->channels<frames) return MGR_ADX_OUTPUT_SMALL;
    /* Validate every encoded scale before committing any caller-visible bytes. */
    for (group=0;group<groups;++group)
        for (ch=0;ch<state->channels;++ch)
            if (be16(input+group*group_bytes+ch*18)&0x8000)
                return MGR_ADX_BAD_BLOCK;
    next=*state;
    for (group=0;group<groups && group*32<frames;++group) {
        for (ch=0;ch<state->channels;++ch) {
            const uint8_t *block=input+group*group_bytes+ch*18;
            int32_t recent=next.history[ch][0],older=next.history[ch][1];
            const int32_t scale=(int32_t)be16(block);
            for (sample=0;sample<32;++sample) {
                const unsigned packed=block[2+sample/2];
                int32_t residual=(int32_t)((sample&1)?packed&15:packed>>4);
                int64_t decoded;
                if (residual>=8) residual-=16;
                decoded=(int64_t)residual*scale+
                        floor4096((int64_t)7400*recent-(int64_t)3343*older);
                if (decoded>INT16_MAX) decoded=INT16_MAX;
                if (decoded<INT16_MIN) decoded=INT16_MIN;
                older=recent;recent=(int32_t)decoded;
                if (group*32+sample<frames)
                    pcm[(group*32+sample)*state->channels+ch]=(int16_t)decoded;
            }
            next.history[ch][0]=recent;next.history[ch][1]=older;
        }
    }
    next.decoded_frames+=frames;*state=next;*frames_written=frames;
    return MGR_ADX_OK;
}
