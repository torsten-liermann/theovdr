/* ehd-replay: Real-time replay & inspection tool for reelbox flight-recorder (.ehdrec) files.
 *
 * Usage:
 *   ehd-replay --info <file.ehdrec>
 *   ehd-replay --export-ts <out.ts> [range opts] <file.ehdrec>
 *   ehd-replay [options] <file.ehdrec>
 *
 * Options:
 *   --stream-only        Only replay HDCH_STREAM1 packets (skip HDCH_OSD)
 *   --pre-only           Stop before the first STALL event marker
 *   --include-failed     Also replay packets where EHDREC_FLAG_SENT_OK was 0
 *   --speed <factor>     Playback speed multiplier (default 1.0, 0 = unthrottled)
 *   --from-rec <N>       First packet record index (0-based, inclusive)
 *   --to-rec <M>         Last packet record index (0-based, inclusive)
 *   --from-ms <ms>       Start offset in ms relative to first record
 *   --to-ms <ms>         End offset in ms relative to first record
 *   --gen-base <N>       Base generation offset added to recorded generations
 *   --wait-after <sec>   Seconds to monitor card after last packet (default 3)
 *   --stall-ms <ms>      Stall detection threshold during replay (default 2500)
 *   --no-off             Do not send HD_PACKET_OFF at the end
 *
 * Exit codes:
 *   0  - Completed without card stall (or --info / --export-ts succeeded)
 *   10 - Card stall reproduced during replay
 *   12 - BAR1 exclusive lock active (reset in progress)
 *   1..4 - Usage / file / hardware error
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <hdchannel.h>
#include <hdshm_user_structs.h>
#include "hdshm_fb.h"
#include "ehd_flightrec.h"

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig)
{
    (void)sig;
    g_stop = 1;
}

static int64_t mono_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000LL + (int64_t)(t.tv_nsec / 1000L);
}

static int read_exact(int fd, void *buf, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    size_t left = n;
    while (left > 0) {
        ssize_t r = read(fd, p, left);
        if (r == 0)
            return 0;
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += r;
        left -= (size_t)r;
    }
    return 1;
}

static const char *pkt_type_name(uint16_t t)
{
    switch (t) {
    case HD_PACKET_CLEAR:    return "CLEAR";
    case HD_PACKET_ES_DATA:  return "ES_DATA";
    case HD_PACKET_TS_DATA:  return "TS_DATA";
    case HD_PACKET_PES_DATA: return "PES_DATA";
    case HD_PACKET_OFF:      return "OFF";
    case HD_PACKET_OSD:      return "OSD";
    case HD_PACKET_AF_DATA:  return "AF_DATA";
    case HD_PACKET_AC3_DATA: return "AC3_DATA";
    case HD_PACKET_RPC_INIT: return "RPC_INIT";
    case HD_PACKET_RPC_CMD:  return "RPC_CMD";
    case HD_PACKET_RPC_DONE: return "RPC_DONE";
    default:                 return "OTHER";
    }
}

static const char *evt_type_name(uint16_t t)
{
    switch (t) {
    case EHDREC_EVT_STALL:          return "STALL";
    case EHDREC_EVT_RECOVERY_START: return "RECOVERY_START";
    case EHDREC_EVT_RECOVERY_END:   return "RECOVERY_END";
    case EHDREC_EVT_INVALIDATE:     return "INVALIDATE";
    case EHDREC_EVT_SAMPLE:         return "SAMPLE";
    case EHDREC_EVT_SHUTDOWN:       return "SHUTDOWN";
    case EHDREC_EVT_MANUAL_DUMP:    return "MANUAL_DUMP";
    default:                        return "EVENT";
    }
}

static int validate_file_hdr(const ehdrec_file_hdr_t *fh)
{
    if (memcmp(fh->magic, EHDREC_FILE_MAGIC, 8) != 0) {
        fprintf(stderr, "ehd-replay: ungueltige Dateikennung (kein EHDREC01)\n");
        return -1;
    }
    if (fh->version != EHDREC_FILE_VERSION || fh->header_size < sizeof(*fh)) {
        fprintf(stderr, "ehd-replay: nicht unterstuetzte Version %u (hdr=%u)\n",
                fh->version, fh->header_size);
        return -1;
    }
    return 0;
}

static int cmd_info(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "ehd-replay: kann '%s' nicht oeffnen: %s\n", path, strerror(errno));
        return 1;
    }
    ehdrec_file_hdr_t fh;
    if (read_exact(fd, &fh, sizeof(fh)) != 1 || validate_file_hdr(&fh) != 0) {
        close(fd);
        return 2;
    }
    if (fh.header_size > sizeof(fh))
        lseek(fd, (off_t)fh.header_size, SEEK_SET);

    time_t wall = (time_t)fh.trigger_wall_sec;
    struct tm tm_buf;
    char tstr[64] = "?";
    if (localtime_r(&wall, &tm_buf))
        strftime(tstr, sizeof(tstr), "%Y-%m-%d %H:%M:%S %Z", &tm_buf);

    printf("Datei        : %s\n", path);
    printf("Ausloeser    : %s (stall_nr=%u trigger_mono=%.3fs)\n",
           tstr, fh.stall_nr, (double)fh.trigger_mono_us / 1e6);
    printf("Fenster      : pre=%ums post=%ums ring_cap=%u B dropped=%u\n",
           fh.pre_window_ms, fh.post_window_ms, fh.ring_cap_bytes, fh.ring_dropped_records);

    uint64_t total_recs = 0, stream_recs = 0, osd_recs = 0, evt_recs = 0;
    uint64_t failed_recs = 0, ts_recs = 0, ts_bytes = 0, total_payload = 0;
    int64_t first_us = -1, last_us = -1, last_print_us = -1;
    uint8_t *buf = NULL;
    size_t buf_cap = 0;

    for (;;) {
        ehdrec_record_hdr_t rh;
        int rc = read_exact(fd, &rh, sizeof(rh));
        if (rc == 0)
            break;
        if (rc < 0 || rh.magic != EHDREC_REC_MAGIC || rh.payload_len > 4U * 1024U * 1024U) {
            printf("  [HINWEIS] Abbruch/unvollstaendiger Satz bei Satz #%llu\n",
                   (unsigned long long)total_recs);
            break;
        }
        if (rh.payload_len > buf_cap) {
            uint8_t *nb = (uint8_t *)realloc(buf, rh.payload_len + 1U);
            if (!nb) {
                free(buf);
                close(fd);
                return 3;
            }
            buf = nb;
            buf_cap = rh.payload_len;
        }
        if (rh.payload_len > 0) {
            if (read_exact(fd, buf, rh.payload_len) != 1) {
                printf("  [HINWEIS] Unvollstaendige Nutzlast bei Satz #%llu\n",
                       (unsigned long long)total_recs);
                break;
            }
            buf[rh.payload_len] = '\0';
        }
        if (first_us < 0)
            first_us = rh.mono_us;
        last_us = rh.mono_us;
        total_recs++;
        total_payload += rh.payload_len;

        double rel_trig = (double)(rh.mono_us - fh.trigger_mono_us) / 1e6;
        if (rh.rec_kind == EHDREC_KIND_STREAM1) {
            stream_recs++;
            if (!(rh.flags & EHDREC_FLAG_SENT_OK))
                failed_recs++;
            if (rh.pkt_type == HD_PACKET_TS_DATA && rh.payload_len >= sizeof(hd_packet_ts_data_t)) {
                ts_recs++;
                ts_bytes += rh.payload_len - sizeof(hd_packet_ts_data_t);
            }
            if (last_print_us < 0 || (rh.mono_us - last_print_us) >= 1000000LL ||
                rh.pkt_type != HD_PACKET_TS_DATA) {
                printf("  [T%+7.3fs] rec#%llu STREAM1 %-8s len=%u ok=%u stc=%d pts=%d frm=%d pic=%dx%d rw=%d/%d\n",
                       rel_trig, (unsigned long long)(total_recs - 1),
                       pkt_type_name(rh.pkt_type), rh.payload_len,
                       (unsigned)(rh.flags & EHDREC_FLAG_SENT_OK),
                       rh.stc, rh.pts, rh.decoder_frames, rh.pic_w, rh.pic_h,
                       rh.stream_rp, rh.stream_wp);
                last_print_us = rh.mono_us;
            }
        } else if (rh.rec_kind == EHDREC_KIND_OSD) {
            osd_recs++;
        } else if (rh.rec_kind == EHDREC_KIND_EVENT) {
            evt_recs++;
            const char *note = (rh.payload_len > 0 && buf) ? (const char *)buf : "";
            if (rh.pkt_type != EHDREC_EVT_SAMPLE || last_print_us < 0 ||
                (rh.mono_us - last_print_us) >= 1000000LL) {
                printf("  [T%+7.3fs] rec#%llu EVENT   %-14s stc=%d pts=%d frm=%d pic=%dx%d rw=%d/%d %s\n",
                       rel_trig, (unsigned long long)(total_recs - 1),
                       evt_type_name(rh.pkt_type),
                       rh.stc, rh.pts, rh.decoder_frames, rh.pic_w, rh.pic_h,
                       rh.stream_rp, rh.stream_wp, note);
                last_print_us = rh.mono_us;
            }
        }
    }

    double span_s = (first_us >= 0 && last_us >= first_us) ? (double)(last_us - first_us) / 1e6 : 0.0;
    printf("Summe        : %llu Saetze (stream1=%llu osd=%llu event=%llu failed=%llu)\n",
           (unsigned long long)total_recs, (unsigned long long)stream_recs,
           (unsigned long long)osd_recs, (unsigned long long)evt_recs,
           (unsigned long long)failed_recs);
    printf("Zeitspanne   : %.3fs | TS-Pakete=%llu (%llu B) | Nutzlast gesamt=%llu B\n",
           span_s, (unsigned long long)ts_recs, (unsigned long long)ts_bytes,
           (unsigned long long)total_payload);

    free(buf);
    close(fd);
    return 0;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "Aufruf:\n"
            "  %s --info <datei.ehdrec>\n"
            "  %s --export-ts <ziel.ts> [Bereichsoptionen] <datei.ehdrec>\n"
            "  %s [--stream-only] [--pre-only] [--include-failed] [--speed F]\n"
            "     [--from-rec N] [--to-rec M] [--from-ms MS] [--to-ms MS]\n"
            "     [--gen-base N] [--wait-after S] [--stall-ms MS] [--no-off] <datei.ehdrec>\n",
            argv0, argv0, argv0);
}

int main(int argc, char **argv)
{
    int mode_info = 0;
    const char *export_ts = NULL;
    int stream_only = 0;
    int pre_only = 0;
    int include_failed = 0;
    int no_off = 0;
    double speed = 1.0;
    int64_t from_rec = 0;
    int64_t to_rec = -1;
    int64_t from_ms = -1;
    int64_t to_ms = -1;
    uint32_t gen_base = 0;
    int wait_after_s = 3;
    int stall_ms = 2500;
    const char *path = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--info") == 0) mode_info = 1;
        else if (strcmp(argv[i], "--export-ts") == 0 && i + 1 < argc) export_ts = argv[++i];
        else if (strcmp(argv[i], "--stream-only") == 0) stream_only = 1;
        else if (strcmp(argv[i], "--pre-only") == 0) pre_only = 1;
        else if (strcmp(argv[i], "--include-failed") == 0) include_failed = 1;
        else if (strcmp(argv[i], "--no-off") == 0) no_off = 1;
        else if (strcmp(argv[i], "--speed") == 0 && i + 1 < argc) speed = atof(argv[++i]);
        else if (strcmp(argv[i], "--from-rec") == 0 && i + 1 < argc) from_rec = atoll(argv[++i]);
        else if (strcmp(argv[i], "--to-rec") == 0 && i + 1 < argc) to_rec = atoll(argv[++i]);
        else if (strcmp(argv[i], "--from-ms") == 0 && i + 1 < argc) from_ms = atoll(argv[++i]);
        else if (strcmp(argv[i], "--to-ms") == 0 && i + 1 < argc) to_ms = atoll(argv[++i]);
        else if (strcmp(argv[i], "--gen-base") == 0 && i + 1 < argc) gen_base = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--wait-after") == 0 && i + 1 < argc) wait_after_s = atoi(argv[++i]);
        else if (strcmp(argv[i], "--stall-ms") == 0 && i + 1 < argc) stall_ms = atoi(argv[++i]);
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "ehd-replay: unbekannte Option '%s'\n", argv[i]);
            usage(argv[0]);
            return 2;
        } else {
            path = argv[i];
        }
    }
    if (!path) {
        usage(argv[0]);
        return 2;
    }
    if (mode_info)
        return cmd_info(path);

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "ehd-replay: kann '%s' nicht oeffnen: %s\n", path, strerror(errno));
        return 1;
    }
    ehdrec_file_hdr_t fh;
    if (read_exact(fd, &fh, sizeof(fh)) != 1 || validate_file_hdr(&fh) != 0) {
        close(fd);
        return 2;
    }
    if (fh.header_size > sizeof(fh))
        lseek(fd, (off_t)fh.header_size, SEEK_SET);

    /* Export-TS mode (no hardware access required) */
    if (export_ts) {
        int out_fd = open(export_ts, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out_fd < 0) {
            fprintf(stderr, "ehd-replay: kann '%s' nicht erstellen: %s\n", export_ts, strerror(errno));
            close(fd);
            return 1;
        }
        uint8_t *buf = NULL;
        size_t buf_cap = 0;
        int64_t pkt_idx = 0;
        int64_t first_us = -1;
        uint64_t written = 0;
        uint32_t last_vpid = 0, last_apid = 0;
        for (;;) {
            ehdrec_record_hdr_t rh;
            if (read_exact(fd, &rh, sizeof(rh)) != 1 || rh.magic != EHDREC_REC_MAGIC ||
                rh.payload_len > 4U * 1024U * 1024U)
                break;
            if (rh.payload_len > buf_cap) {
                uint8_t *nb = (uint8_t *)realloc(buf, rh.payload_len);
                if (!nb) break;
                buf = nb;
                buf_cap = rh.payload_len;
            }
            if (rh.payload_len > 0 && read_exact(fd, buf, rh.payload_len) != 1)
                break;
            if (first_us < 0) first_us = rh.mono_us;
            if (pre_only && rh.rec_kind == EHDREC_KIND_EVENT && rh.pkt_type == EHDREC_EVT_STALL)
                break;
            if (rh.rec_kind != EHDREC_KIND_STREAM1)
                continue;
            if (!include_failed && !(rh.flags & EHDREC_FLAG_SENT_OK))
                continue;
            int64_t cur_idx = pkt_idx++;
            int64_t rel_ms = (rh.mono_us - first_us) / 1000LL;
            if (cur_idx < from_rec || (to_rec >= 0 && cur_idx > to_rec))
                continue;
            if ((from_ms >= 0 && rel_ms < from_ms) || (to_ms >= 0 && rel_ms > to_ms))
                continue;
            if (rh.pkt_type == HD_PACKET_TS_DATA && rh.payload_len > sizeof(hd_packet_ts_data_t)) {
                const hd_packet_ts_data_t *tp = (const hd_packet_ts_data_t *)buf;
                last_vpid = tp->vpid;
                last_apid = tp->apid;
                size_t dlen = rh.payload_len - sizeof(hd_packet_ts_data_t);
                const uint8_t *dp = buf + sizeof(hd_packet_ts_data_t);
                while (dlen > 0) {
                    ssize_t w = write(out_fd, dp, dlen);
                    if (w <= 0) break;
                    dp += w;
                    dlen -= (size_t)w;
                    written += (uint64_t)w;
                }
            }
        }
        printf("EXPORT_TS %s bytes=%llu pkts=%llu vpid=%u apid=%u\n",
               export_ts, (unsigned long long)written, (unsigned long long)(written / 188ULL),
               last_vpid, last_apid);
        free(buf);
        close(out_fd);
        close(fd);
        return 0;
    }

    /* Hardware replay mode */
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    if (hdshm_bar1_use_lock(1) != 0) {
        fprintf(stderr, "ehd-replay: BAR1-Sperre nicht erhalten (Reset aktiv?)\n");
        close(fd);
        return 12;
    }
    if (hd_init(0) != 0) {
        fprintf(stderr, "ehd-replay: hd_init fehlgeschlagen\n");
        hdshm_bar1_use_lock(0);
        close(fd);
        return 1;
    }
    hdshm_area_t *hda_area = hd_get_area(HDID_HDA);
    if (!hda_area || !hda_area->mapped) {
        fprintf(stderr, "ehd-replay: HDA nicht erreichbar\n");
        hd_deinit(0);
        hdshm_bar1_use_lock(0);
        close(fd);
        return 1;
    }
    volatile hd_data_t *hda = (volatile hd_data_t *)hda_area->mapped;

    /* If VDR exited cleanly, it set hdp_enable=0; wake hdplayer via hdctrld before opening channels. */
    if (hda->hdc_running == 1 && (!hda->hdp_running || hda->hd_shutdown)) {
        hda->hd_shutdown = 0;
        hda->active_player[0] = HD_PLAYER_MODE_LIVE;
        hda->player[0].pause = 0;
        hda->osd_flush_count = -1;
        __sync_synchronize();
        hda->hdp_enable = 1;
        __sync_synchronize();
        int64_t wlim = mono_us() + 5000000LL;
        while (!g_stop && mono_us() < wlim) {
            if (hda->hdp_running == 1 && hda->osd_flush_count == 0)
                break;
            usleep(20000);
        }
        if (!hda->hdp_running) {
            fprintf(stderr, "ehd-replay: hdplayer liess sich ueber hdctrld nicht starten (hdp_running=%d)\n",
                    hda->hdp_running);
            hd_free_area(hda_area);
            hd_deinit(0);
            hdshm_bar1_use_lock(0);
            close(fd);
            return 1;
        }
    }

    hd_channel_t *ch_stream = hd_channel_open(HDCH_STREAM1);
    hd_channel_t *ch_osd = stream_only ? NULL : hd_channel_open(HDCH_OSD);
    if (!ch_stream) {
        fprintf(stderr, "ehd-replay: HDCH_STREAM1 nicht verfuegbar\n");
        if (ch_osd) hd_channel_close(ch_osd);
        hd_free_area(hda_area);
        hd_deinit(0);
        hdshm_bar1_use_lock(0);
        close(fd);
        return 1;
    }

    if (gen_base == 0)
        gen_base = (uint32_t)((mono_us() / 1000LL) % 5000LL) + 100U;

    hd_channel_invalidate(ch_stream, 200);
    hda->player[0].pause = 0;
    hda->player[0].trickmode = 1;
    hda->player[0].trickspeed = 0;
    hda->player[0].data_generation = gen_base;
    hda->player_status[0].w = 0;
    hda->player_status[0].h = 0;
    __sync_synchronize();

    uint8_t *buf = NULL;
    size_t buf_cap = 0;
    uint32_t seq_stream = 1, seq_osd = 1;
    int64_t pkt_idx = 0;
    int64_t first_file_us = -1;
    int64_t base_rec_us = -1;
    int64_t base_wall_us = -1;
    int64_t last_stat_us = mono_us();
    int64_t no_prog_since_us = 0;
    int prev_stc = hda->player[0].hde_stc;
    int prev_rp = -1;
    int stall_detected = 0;
    int write_stalls = 0;
    uint64_t sent_stream = 0, sent_osd = 0, sent_bytes = 0;
    int has_gen_map = 0;
    uint32_t first_rec_gen = 0;

    printf("REPLAY_START file=%s speed=%.2f stream_only=%d pre_only=%d gen_base=%u\n",
           path, speed, stream_only, pre_only, gen_base);
    fflush(stdout);

    for (;;) {
        if (g_stop)
            break;
        ehdrec_record_hdr_t rh;
        int rc = read_exact(fd, &rh, sizeof(rh));
        if (rc == 0)
            break;
        if (rc < 0 || rh.magic != EHDREC_REC_MAGIC || rh.payload_len > 4U * 1024U * 1024U) {
            fprintf(stderr, "ehd-replay: Abbruch bei unvollstaendigem Satz\n");
            break;
        }
        if (rh.payload_len > buf_cap) {
            uint8_t *nb = (uint8_t *)realloc(buf, rh.payload_len + 4U);
            if (!nb) break;
            buf = nb;
            buf_cap = rh.payload_len;
        }
        if (rh.payload_len > 0 && read_exact(fd, buf, rh.payload_len) != 1)
            break;

        if (first_file_us < 0)
            first_file_us = rh.mono_us;

        if (rh.rec_kind == EHDREC_KIND_EVENT) {
            if (pre_only && rh.pkt_type == EHDREC_EVT_STALL) {
                printf("  [EVENT] pre-only Stopp vor STALL-Markierung\n");
                break;
            }
            continue;
        }
        if (rh.rec_kind == EHDREC_KIND_OSD && stream_only)
            continue;
        if (rh.rec_kind != EHDREC_KIND_STREAM1 && rh.rec_kind != EHDREC_KIND_OSD)
            continue;
        if (!include_failed && !(rh.flags & EHDREC_FLAG_SENT_OK))
            continue;

        int64_t cur_idx = pkt_idx++;
        int64_t rel_ms = (rh.mono_us - first_file_us) / 1000LL;
        if (cur_idx < from_rec || (to_rec >= 0 && cur_idx > to_rec))
            continue;
        if ((from_ms >= 0 && rel_ms < from_ms) || (to_ms >= 0 && rel_ms > to_ms))
            continue;

        if (rh.payload_len < sizeof(hd_packet_header_t))
            continue;

        /* Real-time pacing based on original mono_us deltas */
        int64_t now = mono_us();
        if (base_rec_us < 0) {
            base_rec_us = rh.mono_us;
            base_wall_us = now;
        } else if (speed > 0.0) {
            int64_t rec_delta = rh.mono_us - base_rec_us;
            if (rec_delta < 0) rec_delta = 0;
            int64_t target_wall = base_wall_us + (int64_t)((double)rec_delta / speed);
            while (!g_stop) {
                now = mono_us();
                int64_t wait_us = target_wall - now;
                if (wait_us <= 500)
                    break;
                if (wait_us > 50000)
                    wait_us = 50000;
                usleep((useconds_t)wait_us);
            }
            if (g_stop)
                break;
        }

        /* Patch sequence number and generation cleanly on a writable packet copy */
        hd_packet_header_t *hdr = (hd_packet_header_t *)buf;
        hdr->magic = HD_PACKET_MAGIC;
        hdr->seq_nr = (rh.rec_kind == EHDREC_KIND_STREAM1) ? seq_stream++ : seq_osd++;
        hdr->packet_size = rh.payload_len;

        if (rh.rec_kind == EHDREC_KIND_STREAM1) {
            uint32_t *gen_ptr = NULL;
            if (hdr->type == HD_PACKET_TS_DATA && rh.payload_len >= sizeof(hd_packet_ts_data_t))
                gen_ptr = &((hd_packet_ts_data_t *)buf)->generation;
            else if (hdr->type == HD_PACKET_PES_DATA && rh.payload_len >= sizeof(hd_packet_pes_data_t))
                gen_ptr = &((hd_packet_pes_data_t *)buf)->generation;
            else if (hdr->type == HD_PACKET_ES_DATA && rh.payload_len >= sizeof(hd_packet_es_data_t))
                gen_ptr = &((hd_packet_es_data_t *)buf)->generation;
            if (gen_ptr) {
                if (!has_gen_map) {
                    first_rec_gen = *gen_ptr;
                    has_gen_map = 1;
                }
                uint32_t mapped = gen_base + (*gen_ptr - first_rec_gen);
                *gen_ptr = mapped;
                hda->player[0].data_generation = mapped;
            }
        }

        hd_channel_t *ch = (rh.rec_kind == EHDREC_KIND_STREAM1) ? ch_stream : ch_osd;
        if (!ch)
            continue;

        int ch_pkt_size = (int)((rh.payload_len + 3U) & 0x7FFFFFFCU);
        void *dst = NULL;
        int64_t w0 = mono_us();
        int got = 0;
        while (!g_stop && (mono_us() - w0) < 5000000LL) {
            got = hd_channel_write_start(ch, &dst, ch_pkt_size, 0);
            if (got > 0)
                break;
            usleep(5000);
        }
        int64_t wdur_ms = (mono_us() - w0) / 1000LL;
        if (wdur_ms > 200) {
            write_stalls++;
            int rp = -1, wp = -1;
            if (ch_stream->control_area && ch_stream->control_area->mapped) {
                volatile hd_channel_control_t *q = (volatile hd_channel_control_t *)ch_stream->control_area->mapped;
                rp = q->read_entry;
                wp = q->write_entry;
            }
            printf("  [T+%6lldms rec#%lld] WRITE_STALL %lldms type=%s pic=%dx%d frm=%d pts=%d stc=%d rw=%d/%d\n",
                   (long long)((mono_us() - base_wall_us) / 1000LL), (long long)cur_idx,
                   (long long)wdur_ms, pkt_type_name(hdr->type),
                   hda->player_status[0].w, hda->player_status[0].h,
                   hda->player[0].decoder_frames, hda->player[0].hde_last_pts,
                   hda->player[0].hde_stc, rp, wp);
            fflush(stdout);
        }
        if (got <= 0 || !dst) {
            printf("  [T+%6lldms rec#%lld] STALL_DETECTED (write timeout 5s) pic=%dx%d frm=%d pts=%d stc=%d\n",
                   (long long)((mono_us() - base_wall_us) / 1000LL), (long long)cur_idx,
                   hda->player_status[0].w, hda->player_status[0].h,
                   hda->player[0].decoder_frames, hda->player[0].hde_last_pts,
                   hda->player[0].hde_stc);
            stall_detected = 1;
            break;
        }
        hdshm_bar_write32(dst, buf, rh.payload_len);
        hd_channel_write_finish(ch, ch_pkt_size);

        if (rh.rec_kind == EHDREC_KIND_STREAM1) {
            sent_stream++;
            sent_bytes += rh.payload_len;
        } else {
            sent_osd++;
        }

        /* Progress & stall check */
        now = mono_us();
        int cur_stc = hda->player[0].hde_stc;
        int cur_rp = -1, cur_wp = -1;
        if (ch_stream->control_area && ch_stream->control_area->mapped) {
            volatile hd_channel_control_t *q = (volatile hd_channel_control_t *)ch_stream->control_area->mapped;
            cur_rp = q->read_entry;
            cur_wp = q->write_entry;
        }
        int pending = (cur_rp >= 0 && cur_wp >= 0 && cur_rp != cur_wp) || (hda->player[0].decoder_frames > 0);
        if (!pending || cur_stc != prev_stc || cur_rp != prev_rp) {
            no_prog_since_us = 0;
            prev_stc = cur_stc;
            prev_rp = cur_rp;
        } else {
            if (no_prog_since_us == 0)
                no_prog_since_us = now;
            if ((now - no_prog_since_us) >= (int64_t)stall_ms * 1000LL) {
                printf("  [T+%6lldms rec#%lld] STALL_DETECTED (kein Fortschritt seit %lldms) pic=%dx%d frm=%d pts=%d stc=%d rw=%d/%d\n",
                       (long long)((now - base_wall_us) / 1000LL), (long long)cur_idx,
                       (long long)((now - no_prog_since_us) / 1000LL),
                       hda->player_status[0].w, hda->player_status[0].h,
                       hda->player[0].decoder_frames, hda->player[0].hde_last_pts,
                       cur_stc, cur_rp, cur_wp);
                stall_detected = 1;
                break;
            }
        }

        if (now - last_stat_us >= 1000000LL) {
            printf("  [T+%6lldms rec#%lld] stream=%llu osd=%llu bytes=%llu pic=%dx%d frm=%d pts=%d stc=%d rw=%d/%d\n",
                   (long long)((now - base_wall_us) / 1000LL), (long long)cur_idx,
                   (unsigned long long)sent_stream, (unsigned long long)sent_osd,
                   (unsigned long long)sent_bytes,
                   hda->player_status[0].w, hda->player_status[0].h,
                   hda->player[0].decoder_frames, hda->player[0].hde_last_pts,
                   cur_stc, cur_rp, cur_wp);
            fflush(stdout);
            last_stat_us = now;
        }
    }

    /* Post-replay drain/observation window */
    if (!stall_detected && !g_stop && wait_after_s > 0 && sent_stream > 0) {
        int64_t wend = mono_us() + (int64_t)wait_after_s * 1000000LL;
        while (!g_stop && mono_us() < wend) {
            usleep(100000);
            int cur_stc = hda->player[0].hde_stc;
            int cur_rp = -1, cur_wp = -1;
            if (ch_stream->control_area && ch_stream->control_area->mapped) {
                volatile hd_channel_control_t *q = (volatile hd_channel_control_t *)ch_stream->control_area->mapped;
                cur_rp = q->read_entry;
                cur_wp = q->write_entry;
            }
            int pending = (cur_rp >= 0 && cur_wp >= 0 && cur_rp != cur_wp) || (hda->player[0].decoder_frames > 0);
            if (!pending || cur_stc != prev_stc || cur_rp != prev_rp) {
                no_prog_since_us = 0;
                prev_stc = cur_stc;
                prev_rp = cur_rp;
            } else {
                if (no_prog_since_us == 0)
                    no_prog_since_us = mono_us();
                if ((mono_us() - no_prog_since_us) >= (int64_t)stall_ms * 1000LL) {
                    printf("  [POST] STALL_DETECTED (kein Fortschritt seit %lldms) pic=%dx%d frm=%d pts=%d stc=%d rw=%d/%d\n",
                           (long long)((mono_us() - no_prog_since_us) / 1000LL),
                           hda->player_status[0].w, hda->player_status[0].h,
                           hda->player[0].decoder_frames, hda->player[0].hde_last_pts,
                           cur_stc, cur_rp, cur_wp);
                    stall_detected = 1;
                    break;
                }
            }
        }
    }

    if (!no_off) {
        hd_packet_off_t off;
        memset(&off, 0, sizeof(off));
        off.header.magic = HD_PACKET_MAGIC;
        off.header.seq_nr = seq_stream++;
        off.header.type = HD_PACKET_OFF;
        off.header.packet_size = sizeof(off);
        void *dst = NULL;
        if (hd_channel_write_start(ch_stream, &dst, (int)sizeof(off), 200) > 0 && dst) {
            hdshm_bar_write32(dst, &off, sizeof(off));
            hd_channel_write_finish(ch_stream, (int)sizeof(off));
        }
    }

    printf("%s file=%s stream=%llu osd=%llu bytes=%llu write_stalls=%d final_pic=%dx%d final_frm=%d\n",
           stall_detected ? "STALL_DETECTED" : "REPLAY_OK",
           path, (unsigned long long)sent_stream, (unsigned long long)sent_osd,
           (unsigned long long)sent_bytes, write_stalls,
           hda->player_status[0].w, hda->player_status[0].h,
           hda->player[0].decoder_frames);
    fflush(stdout);

    free(buf);
    if (ch_osd) hd_channel_close(ch_osd);
    hd_channel_close(ch_stream);
    hd_free_area(hda_area);
    hd_deinit(0);
    hdshm_bar1_use_lock(0);
    close(fd);
    return stall_detected ? 10 : 0;
}
