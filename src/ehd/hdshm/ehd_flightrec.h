#ifndef EHD_FLIGHTREC_H
#define EHD_FLIGHTREC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EHDREC_FILE_MAGIC       "EHDREC01"
#define EHDREC_FILE_VERSION     1U
#define EHDREC_REC_MAGIC        0x52454331U /* 'REC1' */

#define EHDREC_MAX_RING_BYTES   (32U * 1024U * 1024U)
#define EHDREC_DEFAULT_RING_MB  31U
#define EHDREC_DEFAULT_PRE_MS   30000U
#define EHDREC_DEFAULT_POST_MS  10000U
#define EHDREC_DEFAULT_POST_MB  16U
#define EHDREC_MAX_FILES        3U
#define EHDREC_DEFAULT_DIR      "/run/stillstand"

enum ehdrec_kind {
    EHDREC_KIND_STREAM1 = 1,
    EHDREC_KIND_OSD     = 2,
    EHDREC_KIND_EVENT   = 3
};

enum ehdrec_event_type {
    EHDREC_EVT_STALL          = 1,
    EHDREC_EVT_RECOVERY_START = 2,
    EHDREC_EVT_RECOVERY_END   = 3,
    EHDREC_EVT_INVALIDATE     = 4,
    EHDREC_EVT_SAMPLE         = 5,
    EHDREC_EVT_SHUTDOWN       = 6,
    EHDREC_EVT_MANUAL_DUMP    = 7
};

#define EHDREC_FLAG_SENT_OK       (1U << 0)
#define EHDREC_FLAG_POST_ROLL     (1U << 1)
#define EHDREC_FLAG_REPLAYING     (1U << 2)
#define EHDREC_FLAG_TRANSFERRING  (1U << 3)

typedef struct __attribute__((packed)) ehdrec_file_hdr {
    char     magic[8];             /* "EHDREC01" */
    uint32_t version;              /* 1 */
    uint32_t header_size;          /* 64 */
    uint64_t trigger_wall_sec;     /* Unix epoch seconds */
    int64_t  trigger_mono_us;      /* CLOCK_MONOTONIC microseconds */
    uint32_t stall_nr;             /* Watchdog stall counter (0 = manual) */
    uint32_t pre_window_ms;        /* 30000 */
    uint32_t post_window_ms;       /* 10000 */
    uint32_t ring_cap_bytes;       /* Active ring capacity at trigger */
    uint32_t ring_dropped_records; /* Records dropped due to ring size cap */
    uint32_t flags;                /* Reserved / mode flags */
    uint8_t  reserved[8];
} ehdrec_file_hdr_t;

typedef struct __attribute__((packed)) ehdrec_record_hdr {
    uint32_t magic;          /* EHDREC_REC_MAGIC */
    uint32_t payload_len;    /* Bytes immediately following this header */
    int64_t  mono_us;        /* CLOCK_MONOTONIC microseconds */
    uint16_t rec_kind;       /* enum ehdrec_kind */
    uint16_t pkt_type;       /* hd_packet_header_t.type or enum ehdrec_event_type */
    uint32_t seq_nr;         /* Packet sequence number */
    uint32_t flags;          /* EHDREC_FLAG_* */
    int32_t  stc;            /* hda->player[0].hde_stc */
    int32_t  pts;            /* hda->player[0].hde_last_pts */
    int32_t  decoder_frames; /* hda->player[0].decoder_frames */
    int16_t  pic_w;          /* hda->player_status[0].w */
    int16_t  pic_h;          /* hda->player_status[0].h */
    int32_t  stream_rp;      /* chStream1 control->read_entry */
    int32_t  stream_wp;      /* chStream1 control->write_entry */
    uint8_t  hdc_running;    /* hda->hdc_running */
    uint8_t  hdp_running;    /* hda->hdp_running */
    uint8_t  card_state;     /* HdCommChannel::CardState */
    uint8_t  player_flags;   /* pause | (trickmode<<1) | ((trickspeed&0xf)<<4) */
} ehdrec_record_hdr_t;

typedef char ehdrec_assert_file_hdr_size[(sizeof(ehdrec_file_hdr_t) == 64) ? 1 : -1];
typedef char ehdrec_assert_rec_hdr_size[(sizeof(ehdrec_record_hdr_t) == 56) ? 1 : -1];

#ifdef __cplusplus
}
#endif

#endif /* EHD_FLIGHTREC_H */
