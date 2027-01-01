/*
 * Dynamic Adaptive Streaming over HTTP demux
 * Copyright (c) 2017 samsamsam@o2.pl based on HLS demux
 * Copyright (c) 2017 Steven Liu
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */
#include <libxml/parser.h>
#include <time.h>
#include "libavcodec/avcodec.h"
#include "libavutil/avassert.h"
#include "libavutil/bprint.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "libavutil/time.h"
#include "libavutil/parseutils.h"
#include "libavutil/uuid.h"
#include "internal.h"
#include "isom.h"
#include "avio_internal.h"
#include "dash.h"
#include "demux.h"
#include "url.h"
#include "config_components.h"
#include "http.h"

#define INITIAL_BUFFER_SIZE 32768
#define MAX_TIMELINE_SEGMENTS (1 << 24)

struct fragment {
    int64_t url_offset;
    int64_t size;
    int seekable;
    char *url;
};

/*
 * reference to : ISO_IEC_23009-1-DASH-2012
 * Section: 5.3.9.6.2
 * Table: Table 17 — Semantics of SegmentTimeline element
 * */
struct timeline {
    /* starttime: Element or Attribute Name
     * specifies the MPD start time, in @timescale units,
     * the first Segment in the series starts relative to the beginning of the Period.
     * The value of this attribute must be equal to or greater than the sum of the previous S
     * element earliest presentation time and the sum of the contiguous Segment durations.
     * If the value of the attribute is greater than what is expressed by the previous S element,
     * it expresses discontinuities in the timeline.
     * If not present then the value shall be assumed to be zero for the first S element
     * and for the subsequent S elements, the value shall be assumed to be the sum of
     * the previous S element's earliest presentation time and contiguous duration
     * (i.e. previous S@starttime + @duration * (@repeat + 1)).
     * */
    int64_t starttime;
    /* repeat: Element or Attribute Name
     * specifies the repeat count of the number of following contiguous Segments with
     * the same duration expressed by the value of @duration. This value is zero-based
     * (e.g. a value of three means four Segments in the contiguous series).
     * */
    int64_t repeat;
    /* duration: Element or Attribute Name
     * specifies the Segment duration, in units of the value of the @timescale.
     * */
    int64_t duration;
};

/*
 * Each playlist has its own demuxer. If it is currently active,
 * it has an opened AVIOContext too, and potentially an AVPacket
 * containing the next packet from this stream.
 */
struct representation {
    char *url_template;
    FFIOContext pb;
    AVIOContext *input;
    AVFormatContext *parent;
    AVFormatContext *ctx;
    int stream_index;

    char *id;
    char *lang;
    char *role;
    int bandwidth;
    char *dependencyid;
    char *codecs;
    AVRational framerate;
    int width, height, sample_rate, channels;
    int track_rank;
    AVStream **assoc_stream; /* demuxer streams associated with this representation */
    AVCodecParameters **inner_codecpar;
    int nb_assoc_stream;

    int n_fragments;
    struct fragment **fragments; /* VOD list of fragment for profile */

    int n_timelines;
    struct timeline **timelines;

    int64_t first_seq_no;
    int64_t last_seq_no;
    int64_t start_number; /* used in case when we have dynamic list of segment to know which segments are new one*/

    int64_t fragment_duration;
    int64_t fragment_timescale;

    int64_t presentation_timeoffset;
    /* the Period whose segments this representation reads, in ms from
     * availabilityStartTime (live) or from the start of the presentation */
    int64_t period_start;
    int64_t period_duration; /* ms, -1 while the Period is open */
    /* several Periods: the media time of the Period read now, and of the
     * Period that was read first, as presentation time minus media time (in
     * AV_TIME_BASE); the packets are shifted by the difference */
    int64_t part_offset;
    int64_t ts_base;
    char *match_id;   /* stable identity used to find another Period */
    char *match_lang;
    char *match_role;

    int64_t cur_seq_no;
    int64_t cur_seg_offset;
    int64_t cur_seg_size;
    struct fragment *cur_seg;
    int n_open_failures;            /* consecutive open_input failures since last good read */

    /* Currently active Media Initialization Section */
    struct fragment *init_section;
    uint8_t *init_sec_buf;
    uint32_t init_sec_buf_size;
    uint32_t init_sec_data_len;
    uint32_t init_sec_buf_read_offset;
    int64_t cur_timestamp;
    int64_t first_pts;
    int inactive;        /* closed because its streams are discarded or ended */
    int on_demand;       /* listed from the manifest, no packet returned yet */
    int listed;          /* its stream was made from the manifest: time base 1/90000 */
    int ended;           /* read to its end and closed: stays closed until a seek,
                          * or until the caller discards and selects it again */
    int unavailable;     /* the seek target Period has no matching track */
    int drop_pending;    /* switched in: drop the packets before drop_target */
    int64_t drop_target; /* in 90 kHz ticks, on the timeline of the returned packets */
    int is_restart_needed;
    int input_read_done; /* segment read to its end, connection still usable */
    int input_reuse;     /* demuxer restarted: send the next request on that connection */

    char *cenc_decryption_key;
    char *cenc_decryption_keys;
    char *cenc_pssh; /* base64 pssh boxes of the ContentProtection elements, comma separated */
    char *cenc_kid; /* default_KID of a ContentProtection element, as hex */
    enum AVMediaType type;

    /* several Periods: the first packet of a Period is checked against it
     * (part_checked); a Period whose media time does not match its
     * presentationTimeOffset is joined to the end of the last packet
     * (last_end, in the time of the shifted packets) and not trimmed */
    int part_checked;
    int part_trusted;
    int64_t part_shift; /* AV_TIME_BASE */
    int64_t last_end;
};

/* A Period of a manifest with several of them. Its representations only
 * hold the addresses of the segments; they are never opened. */
struct period {
    int64_t start;    /* ms */
    int64_t duration; /* ms, -1 while it is open */
    int mapped[3];    /* representation-to-logical-track ranks per media type */
    int n_videos;
    struct representation **videos;
    int n_audios;
    struct representation **audios;
    int n_subtitles;
    struct representation **subtitles;
};

typedef struct DASHContext {
    const AVClass *class;
    /* timestamp of the last returned audio/video packet or the last seek
     * target, in 90 kHz ticks; only used to place a representation that is
     * switched in during playback */
    int64_t cur_timestamp;
    char *base_url;

    int n_videos;
    struct representation **videos;
    int n_audios;
    struct representation **audios;
    int n_subtitles;
    struct representation **subtitles;

    /* MediaPresentationDescription Attribute */
    int64_t media_presentation_duration;
    int64_t suggested_presentation_delay;
    int64_t availability_start_time;
    int64_t availability_end_time;
    int64_t publish_time;
    int64_t minimum_update_period;
    int64_t time_shift_buffer_depth;
    int64_t min_buffer_time;

    /* Period Attribute */
    uint64_t period_duration;
    uint64_t period_start;
    int n_periods; /* Periods in the last manifest */
    /* the Period that is parsed, in ms (rep->period_start, rep->period_duration) */
    int64_t cur_period_start;
    int64_t cur_period_duration;
    /* A manifest with several Periods: all of them, in the order of the
     * manifest. Set once a manifest has had several Periods, also when a
     * later one has only one. c->videos, c->audios and c->subtitles are then
     * the representations that are read, each in one of the Periods. */
    int multi_period;
    int n_period_list;
    struct period **period_list;

    /* AdaptationSet Attribute */
    char *adaptionset_lang;

    int is_live;
    int is_startover;
    AVIOInterruptCB *interrupt_callback;
    char *allowed_extensions;
    AVDictionary *avio_opts;
    int max_url_size;
    int max_reload;
    char *cenc_decryption_key;
    char *cenc_decryption_keys;
    char *cenc_decryption_video_key;
    char *cenc_decryption_audio_key;
    char *cenc_decryption_key_url;
    int audioRepIdx;
    int videoRepIdx;
    int audio_rep_index;
    int video_rep_index;

    /* Flags for init section*/
    int is_init_section_common_video;
    int is_init_section_common_audio;
    int is_init_section_common_subtitle;

    uint64_t playlist_load_time;
    int fake_last_subtitle;

    /* Common start position for live SegmentTimeline streams, in
     * AV_TIME_BASE units; AV_NOPTS_VALUE until it has been computed. */
    int64_t live_start_time;
    /* Media time subtracted from the timestamps of every representation,
     * in AV_TIME_BASE units; AV_NOPTS_VALUE until the first packet. */
    int64_t first_pts_time;
    /* Option: distance to the live edge in seconds, 0 = automatic */
    int live_delay;
    /* Option: reuse HTTP connections for segments and manifest */
    int http_persistent;
    /* Option: list the representations from the manifest, open the selected */
    int open_on_demand;
    /* Option: the streams of the subtitle representations start discarded */
    int subtitle_default_discard;
    AVIOContext *mpd_pb;
    /* redirect learned from the CDN: requests to redirect_from go to redirect_to */
    char *redirect_from;
    char *redirect_to;
    /* Option: query string added to the url of every segment */
    char *url_add_query;
    /* Option: add the query of the manifest url to the url of every segment */
    int inherit_manifest_query;
    int64_t catalog_period_start;
    int64_t catalog_generation;
    int catalog_dirty;
    AVPacket *pending_packet;
    struct representation *pending_rep;
    AVRational pending_time_base;
} DASHContext;

static int ishttp(const char *url)
{
    const char *proto_name = avio_find_protocol_name(url);
    return proto_name && av_strstart(proto_name, "http", NULL);
}

/* 1 if open_url() reaches the url through http(s), also below crypto */
static int segment_is_http(const char *url)
{
    const char *proto_name = NULL;

    if (av_strstart(url, "crypto", NULL) && (url[6] == '+' || url[6] == ':'))
        proto_name = avio_find_protocol_name(url + 7);
    if (!proto_name)
        proto_name = avio_find_protocol_name(url);

    return proto_name && av_strstart(proto_name, "http", NULL);
}

static int add_url_size(int *url_size, uint64_t len)
{
    if (len > INT_MAX - 0x3F - *url_size)
        return AVERROR(ERANGE);
    *url_size = FFALIGN(*url_size + len, 64);
    return 0;
}

static int64_t get_current_time_in_sec(void)
{
    return  av_gettime() / 1000000;
}

static int64_t get_utc_date_time_insec(AVFormatContext *s, const char *datetime)
{
    struct tm timeinfo;
    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    int ret = 0;
    float second = 0.0;

    /* ISO-8601 date parser */
    if (!datetime)
        return 0;

    ret = sscanf(datetime, "%d-%d-%dT%d:%d:%fZ", &year, &month, &day, &hour, &minute, &second);
    /* year, month, day, hour, minute, second  6 arguments */
    if (ret != 6) {
        av_log(s, AV_LOG_WARNING, "get_utc_date_time_insec get a wrong time format\n");
    }
    timeinfo.tm_year = year - 1900;
    timeinfo.tm_mon  = month - 1;
    timeinfo.tm_mday = day;
    timeinfo.tm_hour = hour;
    timeinfo.tm_min  = minute;
    timeinfo.tm_sec  = (int)second;

    return av_timegm(&timeinfo);
}

static uint32_t get_duration_insec(AVFormatContext *s, const char *duration)
{
    /* ISO-8601 duration parser */
    uint32_t days = 0;
    uint32_t hours = 0;
    uint32_t mins = 0;
    uint32_t secs = 0;
    int size = 0;
    float value = 0;
    char type = '\0';
    const char *ptr = duration;

    while (*ptr) {
        if (*ptr == 'P' || *ptr == 'T') {
            ptr++;
            continue;
        }

        if (sscanf(ptr, "%f%c%n", &value, &type, &size) != 2) {
            av_log(s, AV_LOG_WARNING, "get_duration_insec get a wrong time format\n");
            return 0; /* parser error */
        }
        switch (type) {
        case 'D':
            days = (uint32_t)value;
            break;
        case 'H':
            hours = (uint32_t)value;
            break;
        case 'M':
            mins = (uint32_t)value;
            break;
        case 'S':
            secs = (uint32_t)value;
            break;
        default:
            // handle invalid type
            break;
        }
        ptr += size;
    }
    return  ((days * 24 + hours) * 60 + mins) * 60 + secs;
}

/* ISO-8601 duration in ms, with the fraction of the seconds; -1 if it
 * cannot be read. Period starts of live manifests are hours since 1970. */
static int64_t get_duration_inms(const char *duration)
{
    double total = 0;
    const char *ptr = duration;

    while (ptr && *ptr) {
        double value;
        char type;
        int size = 0;

        if (*ptr == 'P' || *ptr == 'T') {
            ptr++;
            continue;
        }
        if (sscanf(ptr, "%lf%c%n", &value, &type, &size) != 2 || size <= 0)
            return -1;
        switch (type) {
        case 'D': total += value * 86400; break;
        case 'H': total += value * 3600;  break;
        case 'M': total += value * 60;    break;
        case 'S': total += value;         break;
        default:  break;
        }
        ptr += size;
    }
    if (!(total >= 0 && total < INT64_MAX / 1000))
        return -1;
    return (int64_t)(total * 1000 + 0.5);
}

static int64_t get_segment_start_time_based_on_timeline(struct representation *pls, int64_t cur_seq_no)
{
    int64_t start_time = 0;
    int64_t i = 0;
    int64_t j = 0;
    int64_t num = 0;

    cur_seq_no -= pls->first_seq_no;
    if (pls->n_timelines) {
        for (i = 0; i < pls->n_timelines; i++) {
            if (pls->timelines[i]->starttime > 0) {
                start_time = pls->timelines[i]->starttime;
            }
            if (num == cur_seq_no)
                goto finish;

            start_time += pls->timelines[i]->duration;

            if (pls->timelines[i]->repeat == -1) {
                start_time = pls->timelines[i]->duration * cur_seq_no;
                goto finish;
            }

            for (j = 0; j < pls->timelines[i]->repeat; j++) {
                num++;
                if (num == cur_seq_no)
                    goto finish;
                start_time += pls->timelines[i]->duration;
            }
            num++;
        }
    }
finish:
    return start_time;
}

static int64_t calc_next_seg_no_from_timelines(struct representation *pls, int64_t cur_time)
{
    int64_t i = 0;
    int64_t j = 0;
    int64_t num = 0;
    int64_t start_time = 0;

    for (i = 0; i < pls->n_timelines; i++) {
        if (pls->timelines[i]->starttime > 0) {
            start_time = pls->timelines[i]->starttime;
        }
        if (start_time > cur_time)
            goto finish;

        start_time += pls->timelines[i]->duration;
        for (j = 0; j < pls->timelines[i]->repeat; j++) {
            num++;
            if (start_time > cur_time)
                goto finish;
            start_time += pls->timelines[i]->duration;
        }
        num++;
    }

    return -1;

finish:
    return num + pls->first_seq_no;
}

static void free_fragment(struct fragment **seg)
{
    if (!(*seg)) {
        return;
    }
    av_freep(&(*seg)->url);
    av_freep(seg);
}

static void free_fragment_list(struct representation *pls)
{
    int i;

    for (i = 0; i < pls->n_fragments; i++) {
        free_fragment(&pls->fragments[i]);
    }
    av_freep(&pls->fragments);
    pls->n_fragments = 0;
}

static void free_timelines_list(struct representation *pls)
{
    int i;

    for (i = 0; i < pls->n_timelines; i++) {
        av_freep(&pls->timelines[i]);
    }
    av_freep(&pls->timelines);
    pls->n_timelines = 0;
}

static void free_representation(struct representation *pls)
{
    free_fragment_list(pls);
    free_timelines_list(pls);
    free_fragment(&pls->cur_seg);
    free_fragment(&pls->init_section);
    av_freep(&pls->init_sec_buf);
    av_freep(&pls->pb.pub.buffer);
    ff_format_io_close(pls->parent, &pls->input);
    if (pls->ctx) {
        pls->ctx->pb = NULL;
        avformat_close_input(&pls->ctx);
    }

    for (int i = 0; i < pls->nb_assoc_stream; i++)
        avcodec_parameters_free(&pls->inner_codecpar[i]);
    av_freep(&pls->inner_codecpar);
    av_freep(&pls->assoc_stream);
    av_freep(&pls->url_template);
    av_freep(&pls->lang);
    av_freep(&pls->role);
    av_freep(&pls->dependencyid);
    av_freep(&pls->codecs);
    av_freep(&pls->id);
    av_freep(&pls->match_id);
    av_freep(&pls->match_lang);
    av_freep(&pls->match_role);
    av_freep(&pls->cenc_decryption_key);
    av_freep(&pls->cenc_decryption_keys);
    av_freep(&pls->cenc_pssh);
    av_freep(&pls->cenc_kid);
    av_freep(&pls);
}

static void free_video_list(DASHContext *c)
{
    int i;
    for (i = 0; i < c->n_videos; i++) {
        struct representation *pls = c->videos[i];
        free_representation(pls);
    }
    av_freep(&c->videos);
    c->n_videos = 0;
    c->videoRepIdx = 0;
}

static void free_audio_list(DASHContext *c)
{
    int i;
    for (i = 0; i < c->n_audios; i++) {
        struct representation *pls = c->audios[i];
        free_representation(pls);
    }
    av_freep(&c->audios);
    c->n_audios = 0;
    c->audioRepIdx = 0;
}

static void free_subtitle_list(DASHContext *c)
{
    int i;
    for (i = 0; i < c->n_subtitles; i++) {
        struct representation *pls = c->subtitles[i];
        free_representation(pls);
    }
    av_freep(&c->subtitles);
    c->n_subtitles = 0;
}

static void free_period(struct period *p)
{
    for (int i = 0; i < p->n_videos; i++)
        free_representation(p->videos[i]);
    for (int i = 0; i < p->n_audios; i++)
        free_representation(p->audios[i]);
    for (int i = 0; i < p->n_subtitles; i++)
        free_representation(p->subtitles[i]);
    av_freep(&p->videos);
    av_freep(&p->audios);
    av_freep(&p->subtitles);
    av_free(p);
}

static void free_period_list(struct period ***list, int *n)
{
    for (int i = 0; i < *n; i++)
        free_period((*list)[i]);
    av_freep(list);
    *n = 0;
}

static int same_http_host(AVIOContext *pb, const char *url)
{
    char *location = NULL;
    char host1[1024], host2[1024], proto1[10], proto2[10];
    int port1, port2, ret;

    if (av_opt_get(pb, "location", AV_OPT_SEARCH_CHILDREN, (uint8_t **)&location) < 0 || !location)
        return 0;
    av_url_split(proto1, sizeof(proto1), NULL, 0, host1, sizeof(host1), &port1, NULL, 0, location);
    av_url_split(proto2, sizeof(proto2), NULL, 0, host2, sizeof(host2), &port2, NULL, 0, url);
    ret = port1 == port2 && !strcmp(host1, host2) && !strcmp(proto1, proto2);
    av_free(location);
    return ret;
}

/* Send the next request over an already open HTTP connection.
 * The caller closes *pb and opens a new connection if this fails. */
static int open_url_keepalive(AVIOContext **pb, const char *url, AVDictionary **options)
{
#if !CONFIG_HTTP_PROTOCOL
    return AVERROR_PROTOCOL_NOT_FOUND;
#else
    URLContext *uc = ffio_geturlcontext(*pb);

    if (!uc || (*pb)->error || !same_http_host(*pb, url))
        return AVERROR(EINVAL);
    (*pb)->eof_reached = 0;
    return ff_http_do_new_request2(uc, url, options);
#endif
}

/* Open url on *pb - over the connection already open when reuse is set and
 * possible, otherwise over a new one. */
static int open_reuse(AVFormatContext *s, AVIOContext **pb, const char *url,
                      AVDictionary *opts, AVDictionary *opts2, int reuse)
{
    AVDictionary *tmp = NULL;
    int ret = AVERROR(EINVAL);

    if (reuse && *pb) {
        av_dict_copy(&tmp, opts, 0);
        av_dict_copy(&tmp, opts2, 0);
        ret = open_url_keepalive(pb, url, &tmp);
        av_dict_free(&tmp);
        if (ret == AVERROR_EXIT)
            return ret;
        if (ret < 0 && ret != AVERROR_EOF && ret != AVERROR(EINVAL))
            av_log(s, AV_LOG_VERBOSE,
                   "keepalive request failed for '%s' with error: '%s', retrying with new connection\n",
                   url, av_err2str(ret));
    }
    if (ret < 0) {
        ff_format_io_close(s, pb);
        av_dict_copy(&tmp, opts, 0);
        av_dict_copy(&tmp, opts2, 0);
        ret = s->io_open(s, pb, url, AVIO_FLAG_READ, &tmp);
        av_dict_free(&tmp);
    }
    return ret;
}

/* offset of the path in an absolute URL, -1 if there is none */
static int url_path_offset(const char *url)
{
    const char *p = strstr(url, "://");

    if (!p)
        return -1;
    p = strchr(p + 3, '/');
    return p ? p - url : -1;
}

static void forget_redirect(DASHContext *c)
{
    av_freep(&c->redirect_from);
    av_freep(&c->redirect_to);
}

/* Some CDNs answer every request with a redirect to an edge server that keeps
 * the path ("https://cdn/x" -> "https://edge/prefix/cdn/x"). Remember it, so that
 * further requests go straight to that edge: one connection instead of two per
 * request, and one that can be kept alive. */
static void learn_redirect(AVFormatContext *s, DASHContext *c, const char *url, AVIOContext *pb)
{
    char *location = NULL;
    int off = url_path_offset(url);
    size_t len_loc, len_rest;

    if (off < 0 || c->redirect_from)
        return;
    if (av_opt_get(pb, "location", AV_OPT_SEARCH_CHILDREN, (uint8_t **)&location) < 0 || !location)
        return;
    len_loc  = strlen(location);
    len_rest = strlen(url + off);
    if (strcmp(location, url) && len_loc > len_rest &&
        !strcmp(location + len_loc - len_rest, url + off) &&
        url_path_offset(location) >= 0 && url_path_offset(location) <= (int)(len_loc - len_rest)) {
        c->redirect_from = av_strndup(url, off);
        c->redirect_to   = av_strndup(location, len_loc - len_rest);
        if (!c->redirect_from || !c->redirect_to)
            forget_redirect(c);
        else
            av_log(s, AV_LOG_VERBOSE, "Sending further requests for %s to %s\n",
                   c->redirect_from, c->redirect_to);
    }
    av_free(location);
}

static char *map_redirect(DASHContext *c, const char *url)
{
    const char *rest;

    if (!c->redirect_from || !av_strstart(url, c->redirect_from, &rest) || *rest != '/')
        return NULL;
    return av_asprintf("%s%s", c->redirect_to, rest);
}

static int open_url(AVFormatContext *s, AVIOContext **pb, const char *url,
                    AVDictionary **opts, AVDictionary *opts2, int *is_http)
{
    DASHContext *c = s->priv_data;
    AVDictionary *tmp = NULL;
    const char *proto_name = NULL;
    int proto_name_len;
    int ret, reuse;
    char *mapped;

    if (av_strstart(url, "crypto", NULL)) {
        if (url[6] == '+' || url[6] == ':')
            proto_name = avio_find_protocol_name(url + 7);
    }

    if (!proto_name)
        proto_name = avio_find_protocol_name(url);

    if (!proto_name)
        return AVERROR_INVALIDDATA;

    proto_name_len = strlen(proto_name);
    // only http(s) & file are allowed
    if (av_strstart(proto_name, "file", NULL)) {
        if (strcmp(c->allowed_extensions, "ALL") && !av_match_ext(url, c->allowed_extensions)) {
            av_log(s, AV_LOG_ERROR,
                   "Filename extension of \'%s\' is not a common multimedia extension, blocked for security reasons.\n"
                   "If you wish to override this adjust allowed_extensions, you can set it to \'ALL\' to allow all\n",
                   url);
            return AVERROR_INVALIDDATA;
        }
    } else if (av_strstart(proto_name, "http", NULL)) {
        ;
    } else
        return AVERROR_INVALIDDATA;

    if (!strncmp(proto_name, url, proto_name_len) && url[proto_name_len] == ':')
        ;
    else if (av_strstart(url, "crypto", NULL) && !strncmp(proto_name, url + 7, proto_name_len) && url[7 + proto_name_len] == ':')
        ;
    else if (strcmp(proto_name, "file") || !strncmp(url, "file,", 5))
        return AVERROR_INVALIDDATA;

    reuse  = c->http_persistent && av_strstart(proto_name, "http", NULL);
    mapped = reuse ? map_redirect(c, url) : NULL;
    ret = AVERROR(EINVAL);
    if (mapped) {
        ret = open_reuse(s, pb, mapped, *opts, opts2, reuse);
        if (ret < 0 && ret != AVERROR_EXIT) {
            av_log(s, AV_LOG_VERBOSE, "Request to '%s' failed with error: '%s', asking '%s' again\n",
                   mapped, av_err2str(ret), c->redirect_from);
            forget_redirect(c);
        }
        av_free(mapped);
        if (ret == AVERROR_EXIT)
            return ret;
    }
    if (ret < 0) {
        if (!reuse)
            ff_format_io_close(s, pb);
        ret = open_reuse(s, pb, url, *opts, opts2, reuse);
        if (ret >= 0 && reuse)
            learn_redirect(s, c, url, *pb);
    }
    if (ret >= 0) {
        // update cookies on http response with setcookies.
        char *new_cookies = NULL;

        if (!(s->flags & AVFMT_FLAG_CUSTOM_IO))
            av_opt_get(*pb, "cookies", AV_OPT_SEARCH_CHILDREN, (uint8_t**)&new_cookies);

        if (new_cookies) {
            av_dict_set(opts, "cookies", new_cookies, AV_DICT_DONT_STRDUP_VAL);
        }

    }

    av_dict_free(&tmp);

    if (is_http)
        *is_http = av_strstart(proto_name, "http", NULL);

    return ret;
}

static char *get_content_url(xmlNodePtr *baseurl_nodes,
                             int n_baseurl_nodes,
                             int max_url_size,
                             char *rep_id_val,
                             char *rep_bandwidth_val,
                             char *val)
{
    int i;
    char *text;
    char *url = NULL;
    char *tmp_str = av_mallocz(max_url_size);

    if (!tmp_str)
        return NULL;

    for (i = 0; i < n_baseurl_nodes; ++i) {
        if (baseurl_nodes[i] &&
            baseurl_nodes[i]->children &&
            baseurl_nodes[i]->children->type == XML_TEXT_NODE) {
            text = xmlNodeGetContent(baseurl_nodes[i]->children);
            if (text) {
                memset(tmp_str, 0, max_url_size);
                ff_make_absolute_url(tmp_str, max_url_size, "", text);
                xmlFree(text);
            }
        }
    }

    if (val)
        ff_make_absolute_url(tmp_str, max_url_size, tmp_str, val);

    if (rep_id_val) {
        url = av_strireplace(tmp_str, "$RepresentationID$", rep_id_val);
        if (!url) {
            goto end;
        }
        av_strlcpy(tmp_str, url, max_url_size);
    }
    if (rep_bandwidth_val && tmp_str[0] != '\0') {
        // free any previously assigned url before reassigning
        av_free(url);
        url = av_strireplace(tmp_str, "$Bandwidth$", rep_bandwidth_val);
        if (!url) {
            goto end;
        }
    }
end:
    av_free(tmp_str);
    return url;
}

static char *get_val_from_nodes_tab(xmlNodePtr *nodes, const int n_nodes, const char *attrname)
{
    int i;
    char *val;

    for (i = 0; i < n_nodes; ++i) {
        if (nodes[i]) {
            val = xmlGetProp(nodes[i], attrname);
            if (val)
                return val;
        }
    }

    return NULL;
}

static xmlNodePtr find_child_node_by_name(xmlNodePtr rootnode, const char *nodename)
{
    xmlNodePtr node = rootnode;
    if (!node) {
        return NULL;
    }

    node = xmlFirstElementChild(node);
    while (node) {
        if (!av_strcasecmp(node->name, nodename)) {
            return node;
        }
        node = xmlNextElementSibling(node);
    }
    return NULL;
}

/**
 * Add the cenc:pssh boxes (base64) of the ContentProtection elements of node
 * to the comma separated list *pssh, each box once.
 */
static int add_content_protection_pssh(char **pssh, xmlNodePtr node)
{
    for (xmlNodePtr cp = node ? xmlFirstElementChild(node) : NULL; cp; cp = xmlNextElementSibling(cp)) {
        if (av_strcasecmp(cp->name, "ContentProtection"))
            continue;
        for (xmlNodePtr box = xmlFirstElementChild(cp); box; box = xmlNextElementSibling(box)) {
            char *text, *b64, *joined;
            int len = 0;

            if (av_strcasecmp(box->name, "pssh"))
                continue;
            text = xmlNodeGetContent(box);
            if (!text)
                continue;
            b64 = av_strdup(text);
            xmlFree(text);
            if (!b64)
                return AVERROR(ENOMEM);
            for (char *r = b64; *r; r++)
                if (!av_isspace(*r))
                    b64[len++] = *r;
            b64[len] = 0;
            if (!len || (*pssh && strstr(*pssh, b64))) {
                av_free(b64);
                continue;
            }
            joined = *pssh ? av_asprintf("%s,%s", *pssh, b64) : av_strdup(b64);
            av_free(b64);
            if (!joined)
                return AVERROR(ENOMEM);
            av_free(*pssh);
            *pssh = joined;
        }
    }
    return 0;
}

static int add_content_protection_kid(AVFormatContext *s, char **kid, xmlNodePtr node)
{
    for (xmlNodePtr cp = node ? xmlFirstElementChild(node) : NULL; cp; cp = xmlNextElementSibling(cp)) {
        AVUUID kid_bytes;
        char kid_hex[AV_UUID_LEN * 2 + 1];
        xmlChar *default_kid;

        if (av_strcasecmp(cp->name, "ContentProtection") || *kid)
            continue;
        default_kid = xmlGetNsProp(cp, "default_KID", "urn:mpeg:cenc:2013");
        if (!default_kid)
            default_kid = xmlGetProp(cp, "default_KID");
        if (!default_kid)
            continue;
        if (av_uuid_parse((const char *)default_kid, kid_bytes)) {
            av_log(s, AV_LOG_WARNING, "Invalid cenc:default_KID '%s'\n", default_kid);
            xmlFree(default_kid);
            continue;
        }
        ff_data_to_hex(kid_hex, kid_bytes, AV_UUID_LEN, 1);
        kid_hex[sizeof(kid_hex) - 1] = 0;
        *kid = av_strdup(kid_hex);
        xmlFree(default_kid);
        if (!*kid)
            return AVERROR(ENOMEM);
    }
    return 0;
}

static enum AVMediaType get_content_type(xmlNodePtr node)
{
    enum AVMediaType type = AVMEDIA_TYPE_UNKNOWN;
    int i = 0;
    const char *attr;
    char *val = NULL;

    if (node) {
        for (i = 0; i < 2; i++) {
            attr = i ? "mimeType" : "contentType";
            val = xmlGetProp(node, attr);
            if (val) {
                if (av_stristr(val, "video")) {
                    type = AVMEDIA_TYPE_VIDEO;
                } else if (av_stristr(val, "audio")) {
                    type = AVMEDIA_TYPE_AUDIO;
                } else if (av_stristr(val, "text")) {
                    type = AVMEDIA_TYPE_SUBTITLE;
                }
                xmlFree(val);
            }
        }
    }
    return type;
}

static struct fragment *get_fragment(AVFormatContext *s, char *range)
{
    struct fragment *seg = av_mallocz(sizeof(struct fragment));

    if (!seg)
        return NULL;

    seg->size = -1;
    if (range) {
        char *str_end_offset;
        char *str_offset = av_strtok(range, "-", &str_end_offset);
        if (!str_offset || !str_end_offset) {
            av_log(s, AV_LOG_WARNING, "%s will get invalid range\n", range);
            av_freep(&seg);
            return NULL;
        }
        seg->url_offset = strtoll(str_offset, NULL, 10);
        seg->size = strtoll(str_end_offset, NULL, 10) - seg->url_offset + 1;
    }

    return seg;
}

static int parse_manifest_segmenturlnode(AVFormatContext *s, struct representation *rep,
                                         xmlNodePtr fragmenturl_node,
                                         xmlNodePtr *baseurl_nodes,
                                         char *rep_id_val,
                                         char *rep_bandwidth_val)
{
    DASHContext *c = s->priv_data;
    char *initialization_val = NULL;
    char *media_val = NULL;
    char *range_val = NULL;
    int max_url_size = c ? c->max_url_size: MAX_URL_SIZE;
    int err;

    if (!av_strcasecmp(fragmenturl_node->name, "Initialization")) {
        initialization_val = xmlGetProp(fragmenturl_node, "sourceURL");
        range_val = xmlGetProp(fragmenturl_node, "range");
        if (initialization_val || range_val) {
            free_fragment(&rep->init_section);
            rep->init_section = get_fragment(s, range_val);
            xmlFree(range_val);
            if (!rep->init_section) {
                xmlFree(initialization_val);
                return AVERROR(ENOMEM);
            }
            rep->init_section->url = get_content_url(baseurl_nodes, 4,
                                                     max_url_size,
                                                     rep_id_val,
                                                     rep_bandwidth_val,
                                                     initialization_val);
            xmlFree(initialization_val);
            if (!rep->init_section->url) {
                av_freep(&rep->init_section);
                return AVERROR(ENOMEM);
            }
        }
    } else if (!av_strcasecmp(fragmenturl_node->name, "SegmentURL")) {
        media_val = xmlGetProp(fragmenturl_node, "media");
        range_val = xmlGetProp(fragmenturl_node, "mediaRange");
        if (media_val || range_val) {
            struct fragment *seg = get_fragment(s, range_val);
            xmlFree(range_val);
            if (!seg) {
                xmlFree(media_val);
                return AVERROR(ENOMEM);
            }
            seg->url = get_content_url(baseurl_nodes, 4,
                                       max_url_size,
                                       rep_id_val,
                                       rep_bandwidth_val,
                                       media_val);
            xmlFree(media_val);
            if (!seg->url) {
                av_free(seg);
                return AVERROR(ENOMEM);
            }
            err = av_dynarray_add_nofree(&rep->fragments, &rep->n_fragments, seg);
            if (err < 0) {
                free_fragment(&seg);
                return err;
            }
        }
    }

    return 0;
}

static int parse_manifest_segmenttimeline(AVFormatContext *s, struct representation *rep,
                                          xmlNodePtr fragment_timeline_node)
{
    xmlAttrPtr attr = NULL;
    char *val  = NULL;
    int err;

    if (!av_strcasecmp(fragment_timeline_node->name, "S")) {
        struct timeline *tml = av_mallocz(sizeof(struct timeline));
        if (!tml) {
            return AVERROR(ENOMEM);
        }
        attr = fragment_timeline_node->properties;
        while (attr) {
            val = xmlGetProp(fragment_timeline_node, attr->name);

            if (!val) {
                av_free(tml);
                return AVERROR(ENOMEM);
            }

            if (!av_strcasecmp(attr->name, "t")) {
                tml->starttime = (int64_t)strtoll(val, NULL, 10);
            } else if (!av_strcasecmp(attr->name, "r")) {
                tml->repeat =(int64_t) strtoll(val, NULL, 10);
            } else if (!av_strcasecmp(attr->name, "d")) {
                tml->duration = (int64_t)strtoll(val, NULL, 10);
            }
            attr = attr->next;
            xmlFree(val);
        }
        err = av_dynarray_add_nofree(&rep->timelines, &rep->n_timelines, tml);
        if (err < 0) {
            av_free(tml);
            return err;
        }
    }

    return 0;
}

static int resolve_content_path(AVFormatContext *s, const char *url, int *max_url_size, xmlNodePtr *baseurl_nodes, int n_baseurl_nodes)
{
    char *tmp_str = NULL;
    char *path = NULL;
    xmlNodePtr node = NULL;
    char *baseurl = NULL;
    char *root_url = NULL;
    char *text = NULL;
    char *tmp = NULL;
    int rootId = 0;
    int updated = 0;
    int i;
    int tmp_max_url_size = 0;
    uint64_t url_len = strlen(url);

    for (i = n_baseurl_nodes-1; i >= 0 ; i--) {
        text = xmlNodeGetContent(baseurl_nodes[i]);
        if (!text)
            continue;
        url_len += strlen(text);
        if (ishttp(text)) {
            xmlFree(text);
            break;
        }
        xmlFree(text);
    }

    updated = add_url_size(&tmp_max_url_size, url_len);
    if (updated < 0)
        goto end;
    path = av_mallocz(tmp_max_url_size + 2);
    tmp_str = av_mallocz(tmp_max_url_size + 2);
    if (!tmp_str || !path) {
        updated = AVERROR(ENOMEM);
        goto end;
    }

    if (ishttp(url)) {
        const char *colon = strchr(url, ':');
        if (colon && colon[1] == '/' && colon[2] == '/') {
            updated = ff_make_absolute_url(path, tmp_max_url_size + 2, url, ".");
            if (updated < 0)
                goto end;
        }
    }
    for (rootId = n_baseurl_nodes - 1; rootId > 0; rootId --) {
        if (!(node = baseurl_nodes[rootId])) {
            continue;
        }
        text = xmlNodeGetContent(node);
        if (!text) {
            updated = AVERROR(ENOMEM);
            goto end;
        }
        if (ishttp(text)) {
            xmlFree(text);
            break;
        }
        xmlFree(text);
    }

    node = baseurl_nodes[rootId];
    baseurl = xmlNodeGetContent(node);
    if (baseurl)
        tmp = xmlRealloc(baseurl, xmlStrlen(baseurl) + 2);
    if (!tmp) {
        updated = AVERROR(ENOMEM);
        goto end;
    }
    baseurl = tmp;
    root_url = (av_strcasecmp(baseurl, "")) ? baseurl : path;
    if (node) {
        xmlChar *escaped = xmlEncodeSpecialChars(NULL, root_url);
        if (!escaped) {
            updated = AVERROR(ENOMEM);
            goto end;
        }
        xmlNodeSetContent(node, escaped);
        xmlFree(escaped);
        updated = 1;
    }

    if (path != root_url)
        av_strlcpy(path, root_url, tmp_max_url_size + 2);
    for (i = rootId + 1; i < n_baseurl_nodes; ++i) {
        text = xmlNodeGetContent(baseurl_nodes[i]);
        if (text) {
            xmlChar *escaped;
            updated = ff_make_absolute_url(tmp_str, tmp_max_url_size + 2, path, text);
            xmlFree(text);
            if (updated < 0)
                goto end;
            escaped = xmlEncodeSpecialChars(NULL, tmp_str);
            if (!escaped) {
                updated = AVERROR(ENOMEM);
                goto end;
            }
            xmlNodeSetContent(baseurl_nodes[i], escaped);
            updated = 1;
            xmlFree(escaped);
            av_strlcpy(path, tmp_str, tmp_max_url_size + 2);
        }
    }

end:
    if (tmp_max_url_size > *max_url_size) {
        *max_url_size = tmp_max_url_size;
    }
    av_free(path);
    av_free(tmp_str);
    xmlFree(baseurl);
    return updated;

}

#define SET_REPRESENTATION_SEQUENCE_BASE_INFO(arg, cnt) { \
        val = get_val_from_nodes_tab((arg), (cnt), "duration"); \
        if (val) { \
            int64_t fragment_duration = (int64_t) strtoll(val, NULL, 10); \
            if (fragment_duration < 0) { \
                av_log(s, AV_LOG_WARNING, "duration invalid, autochanged to 0.\n"); \
                fragment_duration = 0; \
            } \
            rep->fragment_duration = fragment_duration; \
            av_log(s, AV_LOG_TRACE, "rep->fragment_duration = [%"PRId64"]\n", rep->fragment_duration); \
            xmlFree(val); \
        } \
        val = get_val_from_nodes_tab((arg), (cnt), "timescale"); \
        if (val) { \
            int64_t fragment_timescale = (int64_t) strtoll(val, NULL, 10); \
            if (fragment_timescale < 0) { \
                av_log(s, AV_LOG_WARNING, "timescale invalid, autochanged to 0.\n"); \
                fragment_timescale = 0; \
            } \
            rep->fragment_timescale = fragment_timescale; \
            av_log(s, AV_LOG_TRACE, "rep->fragment_timescale = [%"PRId64"]\n", rep->fragment_timescale); \
            xmlFree(val); \
        } \
        val = get_val_from_nodes_tab((arg), (cnt), "startNumber"); \
        if (val) { \
            int64_t start_number = (int64_t) strtoll(val, NULL, 10); \
            if (start_number < 0) { \
                av_log(s, AV_LOG_WARNING, "startNumber invalid, autochanged to 0.\n"); \
                start_number = 0; \
            } \
            rep->start_number = rep->first_seq_no = start_number; \
            av_log(s, AV_LOG_TRACE, "rep->first_seq_no = [%"PRId64"]\n", rep->first_seq_no); \
            xmlFree(val); \
        } \
    }

static void parse_presentation_timeoffset(AVFormatContext *s, struct representation *rep,
                                          xmlNodePtr *nodes, int count)
{
    char *val = get_val_from_nodes_tab(nodes, count, "presentationTimeOffset");

    if (val) {
        int64_t offset = strtoll(val, NULL, 10);
        if (offset < 0) {
            av_log(s, AV_LOG_WARNING, "presentationTimeOffset invalid, autochanged to 0.\n");
            offset = 0;
        }
        rep->presentation_timeoffset = offset;
        if (offset && !rep->fragment_timescale)
            rep->fragment_timescale = 1;
        av_log(s, AV_LOG_TRACE, "rep->presentation_timeoffset = [%"PRId64"]\n", offset);
        xmlFree(val);
    }
}


/* The channels an AudioChannelConfiguration stands for, 0 if not known */
static int channel_count(const char *scheme, const char *value)
{
    /* speaker positions of the Dolby scheme that are a pair, from the first bit */
    static const uint16_t pairs = 0x0674;
    char *end;
    long n;

    if (scheme && strstr(scheme, "dolby") && strlen(value) == 4) {
        n = strtol(value, &end, 16);
        return *end || n <= 0 ? 0 : av_popcount(n) + av_popcount(n & pairs);
    }
    n = strtol(value, &end, 10);
    if (end == value || *end || n <= 0 || n > 64)
        return 0;
    /* an index into the table of ISO/IEC 23001-8, equal to the count up to 6 */
    if (scheme && (strstr(scheme, "ChannelConfiguration") || strstr(scheme, "23003:3")))
        switch (n) {
        case 7: case 12: case 14: return 8;
        case 11:                  return 7;
        case 9:                   return 3;
        case 10:                  return 4;
        case 13:                  return 24;
        }
    return n;
}

static int parse_manifest_representation(AVFormatContext *s, const char *url,
                                         xmlNodePtr node,
                                         xmlNodePtr adaptionset_node,
                                         xmlNodePtr mpd_baseurl_node,
                                         xmlNodePtr period_baseurl_node,
                                         xmlNodePtr period_segmenttemplate_node,
                                         xmlNodePtr period_segmentlist_node,
                                         xmlNodePtr fragment_template_node,
                                         xmlNodePtr content_component_node,
                                         xmlNodePtr adaptionset_baseurl_node,
                                         xmlNodePtr adaptionset_segmentlist_node,
                                         xmlNodePtr adaptionset_supplementalproperty_node)
{
    int32_t ret = 0;
    DASHContext *c = s->priv_data;
    struct representation *rep = NULL;
    struct fragment *seg = NULL;
    xmlNodePtr representation_segmenttemplate_node = NULL;
    xmlNodePtr representation_baseurl_node = NULL;
    xmlNodePtr representation_segmentlist_node = NULL;
    xmlNodePtr segmentlists_tab[3];
    xmlNodePtr fragment_timeline_node = NULL;
    xmlNodePtr fragment_templates_tab[5];
    char *val = NULL;
    xmlNodePtr baseurl_nodes[4];
    xmlNodePtr representation_node = node;
    char *rep_bandwidth_val = NULL;
    char *rep_codecs_val = NULL;
    char *rep_dependencyid_val = NULL;
    enum AVMediaType type = AVMEDIA_TYPE_UNKNOWN;

    // try get information from representation
    if (type == AVMEDIA_TYPE_UNKNOWN)
        type = get_content_type(representation_node);
    // try get information from contentComponen
    if (type == AVMEDIA_TYPE_UNKNOWN)
        type = get_content_type(content_component_node);
    // try get information from adaption set
    if (type == AVMEDIA_TYPE_UNKNOWN)
        type = get_content_type(adaptionset_node);
    if (type != AVMEDIA_TYPE_VIDEO && type != AVMEDIA_TYPE_AUDIO &&
        type != AVMEDIA_TYPE_SUBTITLE) {
        av_log(s, AV_LOG_VERBOSE, "Parsing '%s' - skip not supported representation type\n", url);
        return 0;
    }

    // convert selected representation to our internal struct
    rep = av_mallocz(sizeof(struct representation));
    if (!rep)
        return AVERROR(ENOMEM);
    if (c->adaptionset_lang) {
        rep->lang = av_strdup(c->adaptionset_lang);
        if (!rep->lang) {
            av_log(s, AV_LOG_ERROR, "alloc language memory failure\n");
            av_freep(&rep);
            return AVERROR(ENOMEM);
        }
    }

    rep->parent = s;
    {
        xmlNodePtr role = find_child_node_by_name(adaptionset_node, "Role");
        char *value = role ? xmlGetProp(role, "value") : NULL;
        if (value) {
            rep->role = av_strdup(value);
            xmlFree(value);
            if (!rep->role)
                goto enomem;
        }
    }
    rep->period_start = c->cur_period_start;
    rep->period_duration = c->cur_period_duration;
    rep->type = type;
    rep->first_pts = type == AVMEDIA_TYPE_SUBTITLE ? INT64_C(0) : INT64_MIN; // PTS correction is needed only for non subtitle stream
    representation_segmenttemplate_node = find_child_node_by_name(representation_node, "SegmentTemplate");
    representation_baseurl_node = find_child_node_by_name(representation_node, "BaseURL");
    representation_segmentlist_node = find_child_node_by_name(representation_node, "SegmentList");
    rep_bandwidth_val = xmlGetProp(representation_node, "bandwidth");
    rep_dependencyid_val = xmlGetProp(representation_node, "dependencyId");
    rep_codecs_val = xmlGetProp(representation_node, "codecs");
    if (!rep_codecs_val)
        rep_codecs_val = xmlGetProp(adaptionset_node, "codecs");
    val               = xmlGetProp(representation_node, "id");
    if (val) {
        rep->id = av_strdup(val);
        xmlFree(val);
        if (!rep->id)
            goto enomem;
    }

    val = xmlGetProp(representation_node, "cenc_decryption_key");
    if (val) {
        rep->cenc_decryption_key = av_strdup(val);
        av_log(s, AV_LOG_VERBOSE, "Setting key for %s\n", rep->id);
        xmlFree(val);
        if (!rep->cenc_decryption_key)
            goto enomem;
    }
    else
    {
        if (type == AVMEDIA_TYPE_VIDEO && c->cenc_decryption_video_key != NULL)
        {
            rep->cenc_decryption_key = av_strdup(c->cenc_decryption_video_key);
            if (!rep->cenc_decryption_key)
                goto enomem;
            av_log(s, AV_LOG_VERBOSE, "Setting video key for %s\n", rep->id);
        }
        else if (type == AVMEDIA_TYPE_AUDIO && c->cenc_decryption_audio_key != NULL)
        {
            rep->cenc_decryption_key = av_strdup(c->cenc_decryption_audio_key);
            if (!rep->cenc_decryption_key)
                goto enomem;
            av_log(s, AV_LOG_VERBOSE, "Setting audio key for %s\n", rep->id);
        }
    }

    val = xmlGetProp(representation_node, "cenc_decryption_keys");
    if (val) {
        rep->cenc_decryption_keys = av_strdup(val);
        av_log(s, AV_LOG_VERBOSE, "Setting keys for %s\n", rep->id);
        xmlFree(val);
        if (!rep->cenc_decryption_keys)
            goto enomem;
    }

    if (c->cenc_decryption_key_url &&
        (add_content_protection_pssh(&rep->cenc_pssh, adaptionset_node) < 0 ||
         add_content_protection_pssh(&rep->cenc_pssh, representation_node) < 0 ||
         add_content_protection_kid(s, &rep->cenc_kid, representation_node) < 0 ||
         add_content_protection_kid(s, &rep->cenc_kid, adaptionset_node) < 0))
        goto enomem;

    baseurl_nodes[0] = mpd_baseurl_node;
    baseurl_nodes[1] = period_baseurl_node;
    baseurl_nodes[2] = adaptionset_baseurl_node;
    baseurl_nodes[3] = representation_baseurl_node;

    ret = resolve_content_path(s, url, &c->max_url_size, baseurl_nodes, 4);
    if (ret <= 0)
        goto free;
    ret = add_url_size(&c->max_url_size,
                       (rep->id ? strlen(rep->id) : 0) +
                       (rep_bandwidth_val ? strlen(rep_bandwidth_val) : 0));
    if (ret < 0)
        goto free;
    if (representation_segmenttemplate_node || fragment_template_node || period_segmenttemplate_node) {
        fragment_timeline_node = NULL;
        fragment_templates_tab[0] = representation_segmenttemplate_node;
        fragment_templates_tab[1] = adaptionset_segmentlist_node;
        fragment_templates_tab[2] = fragment_template_node;
        fragment_templates_tab[3] = period_segmenttemplate_node;
        fragment_templates_tab[4] = period_segmentlist_node;

        val = get_val_from_nodes_tab(fragment_templates_tab, 4, "initialization");
        if (val) {
            rep->init_section = av_mallocz(sizeof(struct fragment));
            if (!rep->init_section) {
                xmlFree(val);
                goto enomem;
            }
            ret = add_url_size(&c->max_url_size, strlen(val));
            if (ret < 0) {
                xmlFree(val);
                goto free;
            }
            rep->init_section->url = get_content_url(baseurl_nodes, 4,
                                                     c->max_url_size, rep->id,
                                                     rep_bandwidth_val, val);
            xmlFree(val);
            if (!rep->init_section->url)
                goto enomem;
            rep->init_section->size = -1;
        }
        val = get_val_from_nodes_tab(fragment_templates_tab, 4, "media");
        if (val) {
            ret = add_url_size(&c->max_url_size, strlen(val));
            if (ret < 0) {
                xmlFree(val);
                goto free;
            }
            rep->url_template = get_content_url(baseurl_nodes, 4,
                                                c->max_url_size, rep->id,
                                                rep_bandwidth_val, val);
            xmlFree(val);
        }
        SET_REPRESENTATION_SEQUENCE_BASE_INFO(fragment_templates_tab, 4);
        parse_presentation_timeoffset(s, rep, fragment_templates_tab, 4);
        if (adaptionset_supplementalproperty_node) {
            char *scheme_id_uri = xmlGetProp(adaptionset_supplementalproperty_node, "schemeIdUri");
            if (scheme_id_uri) {
                int is_last_segment_number = !av_strcasecmp(scheme_id_uri, "http://dashif.org/guidelines/last-segment-number");
                xmlFree(scheme_id_uri);
                if (is_last_segment_number) {
                    val = xmlGetProp(adaptionset_supplementalproperty_node, "value");
                    if (!val) {
                        av_log(s, AV_LOG_ERROR, "Missing value attribute in adaptionset_supplementalproperty_node\n");
                    } else {
                        rep->last_seq_no = (int64_t)strtoll(val, NULL, 10) - 1;
                        xmlFree(val);
                    }
                }
            }
        }

        fragment_timeline_node = find_child_node_by_name(representation_segmenttemplate_node, "SegmentTimeline");

        if (!fragment_timeline_node)
            fragment_timeline_node = find_child_node_by_name(fragment_template_node, "SegmentTimeline");
        if (!fragment_timeline_node)
            fragment_timeline_node = find_child_node_by_name(adaptionset_segmentlist_node, "SegmentTimeline");
        if (!fragment_timeline_node)
            fragment_timeline_node = find_child_node_by_name(period_segmentlist_node, "SegmentTimeline");
        if (fragment_timeline_node) {
            fragment_timeline_node = xmlFirstElementChild(fragment_timeline_node);
            while (fragment_timeline_node) {
                ret = parse_manifest_segmenttimeline(s, rep, fragment_timeline_node);
                if (ret < 0)
                    goto free;
                fragment_timeline_node = xmlNextElementSibling(fragment_timeline_node);
            }
        }
    } else if (representation_baseurl_node && !representation_segmentlist_node) {
        xmlNodePtr bases[] = {
            find_child_node_by_name(representation_node, "SegmentBase"),
            find_child_node_by_name(adaptionset_node, "SegmentBase"),
            find_child_node_by_name(adaptionset_node->parent, "SegmentBase"),
        };
        SET_REPRESENTATION_SEQUENCE_BASE_INFO(bases, FF_ARRAY_ELEMS(bases));
        parse_presentation_timeoffset(s, rep, bases, FF_ARRAY_ELEMS(bases));
        seg = av_mallocz(sizeof(struct fragment));
        if (!seg)
            goto enomem;
        ret = av_dynarray_add_nofree(&rep->fragments, &rep->n_fragments, seg);
        if (ret < 0) {
            av_free(seg);
            goto free;
        }
        seg->url = get_content_url(baseurl_nodes, 4, c->max_url_size,
                                   rep->id, rep_bandwidth_val, NULL);
        if (!seg->url)
            goto enomem;
        seg->size = -1;
        seg->seekable = 1;
    } else if (representation_segmentlist_node) {
        // TODO: https://www.brendanlong.com/the-structure-of-an-mpeg-dash-mpd.html
        // http://www-itec.uni-klu.ac.at/dash/ddash/mpdGenerator.php?fragmentlength=15&type=full
        xmlNodePtr fragmenturl_node = NULL;
        segmentlists_tab[0] = representation_segmentlist_node;
        segmentlists_tab[1] = adaptionset_segmentlist_node;
        segmentlists_tab[2] = period_segmentlist_node;

        SET_REPRESENTATION_SEQUENCE_BASE_INFO(segmentlists_tab, 3)
        parse_presentation_timeoffset(s, rep, segmentlists_tab, 3);
        fragmenturl_node = xmlFirstElementChild(representation_segmentlist_node);
        while (fragmenturl_node) {
            ret = parse_manifest_segmenturlnode(s, rep, fragmenturl_node,
                                                baseurl_nodes, rep->id,
                                                rep_bandwidth_val);
            if (ret < 0)
                goto free;
            fragmenturl_node = xmlNextElementSibling(fragmenturl_node);
        }
        /* a single file is read by its demuxer like one from a BaseURL, which
         * may have to seek in it (the index at the end, dash_seek()) */
        if (rep->n_fragments == 1 && !rep->init_section && !c->is_live)
            rep->fragments[0]->seekable = 1;

        fragment_timeline_node = find_child_node_by_name(adaptionset_segmentlist_node, "SegmentTimeline");
        if (!fragment_timeline_node)
            fragment_timeline_node = find_child_node_by_name(period_segmentlist_node, "SegmentTimeline");
        if (fragment_timeline_node) {
            fragment_timeline_node = xmlFirstElementChild(fragment_timeline_node);
            while (fragment_timeline_node) {
                ret = parse_manifest_segmenttimeline(s, rep, fragment_timeline_node);
                if (ret < 0)
                    goto free;
                fragment_timeline_node = xmlNextElementSibling(fragment_timeline_node);
            }
        }
    } else {
        av_log(s, AV_LOG_ERROR, "Unknown format of Representation node id '%s' \n",
               rep->id ? rep->id : "");
        goto free;
    }

    int64_t nb_timeline_segments = 0;
    for (int i = 0; i < rep->n_timelines; i++) {
        nb_timeline_segments += av_clip64(rep->timelines[i]->repeat, 0, INT_MAX) + 1;
        if (nb_timeline_segments > MAX_TIMELINE_SEGMENTS) {
            av_log(s, AV_LOG_ERROR, "Too many segments in SegmentTimeline\n");
            ret = AVERROR_INVALIDDATA;
            goto free;
        }
    }

    if (rep->fragment_duration > 0 && !rep->fragment_timescale)
        rep->fragment_timescale = 1;
    rep->bandwidth = rep_bandwidth_val ? atoi(rep_bandwidth_val) : 0;
    if (rep_dependencyid_val) {
        rep->dependencyid = av_strdup(rep_dependencyid_val);
        if (!rep->dependencyid) {
            xmlFree(rep_dependencyid_val);
            goto enomem;
        }
    }
    if (rep_codecs_val) {
        rep->codecs = av_strdup(rep_codecs_val);
        if (!rep->codecs) {
            xmlFree(rep_codecs_val);
            goto enomem;
        }
    }
    {
        xmlNodePtr nodes[] = { representation_node, adaptionset_node };
        xmlNodePtr channel_node = find_child_node_by_name(representation_node, "AudioChannelConfiguration");
        if (!channel_node)
            channel_node = find_child_node_by_name(adaptionset_node, "AudioChannelConfiguration");
        val = get_val_from_nodes_tab(nodes, 2, "width");
        if (val) {
            rep->width = FFMAX(atoi(val), 0);
            xmlFree(val);
        }
        val = get_val_from_nodes_tab(nodes, 2, "height");
        if (val) {
            rep->height = FFMAX(atoi(val), 0);
            xmlFree(val);
        }
        val = get_val_from_nodes_tab(nodes, 2, "audioSamplingRate");
        if (val) {
            rep->sample_rate = FFMAX(atoi(val), 0);
            xmlFree(val);
        }
        val = channel_node ? xmlGetProp(channel_node, "value") : NULL;
        if (val) {
            char *scheme = xmlGetProp(channel_node, "schemeIdUri");
            rep->channels = channel_count(scheme, val);
            if (scheme)
                xmlFree(scheme);
            xmlFree(val);
        }
    }
    rep->framerate = av_make_q(0, 0);
    if (type == AVMEDIA_TYPE_VIDEO) {
        char *rep_framerate_val = xmlGetProp(representation_node, "frameRate");
        if (!rep_framerate_val)
            rep_framerate_val = xmlGetProp(adaptionset_node, "frameRate");
        if (rep_framerate_val) {
            ret = av_parse_video_rate(&rep->framerate, rep_framerate_val);
            if (ret < 0)
                av_log(s, AV_LOG_VERBOSE, "Ignoring invalid frame rate '%s'\n", rep_framerate_val);
            xmlFree(rep_framerate_val);
        }
    }

    switch (type) {
    case AVMEDIA_TYPE_VIDEO:
        if((c->video_rep_index < 0) || (c->videoRepIdx == c->video_rep_index))
        {
          ret = av_dynarray_add_nofree(&c->videos, &c->n_videos, rep);
          c->videoRepIdx++;
        }
        else
        {
          c->videoRepIdx++;
          ret = 0;
          goto free;
        }
        break;
    case AVMEDIA_TYPE_AUDIO:
        if((c->audio_rep_index < 0) || (c->audioRepIdx == c->audio_rep_index))
        {
          ret = av_dynarray_add_nofree(&c->audios, &c->n_audios, rep);
          c->audioRepIdx++;
        }
        else
        {
          c->audioRepIdx++;
          ret = 0;
          goto free;
        }
        break;
    case AVMEDIA_TYPE_SUBTITLE:
        if((c->video_rep_index >= 0) || (c->audio_rep_index >= 0)) // skeep subtitle
        {
          ret = 0;
          goto free;
        }
        ret = av_dynarray_add_nofree(&c->subtitles, &c->n_subtitles, rep);
        break;
    }
    if (ret < 0)
        goto free;

end:
    if (rep_bandwidth_val)
        xmlFree(rep_bandwidth_val);
    if (rep_dependencyid_val)
        xmlFree(rep_dependencyid_val);
    if (rep_codecs_val)
        xmlFree(rep_codecs_val);

    return ret;
enomem:
    ret = AVERROR(ENOMEM);
free:
    free_representation(rep);
    goto end;
}

static int parse_manifest_adaptationset_attr(AVFormatContext *s, xmlNodePtr adaptionset_node)
{
    DASHContext *c = s->priv_data;

    if (!adaptionset_node) {
        av_log(s, AV_LOG_WARNING, "Cannot get AdaptionSet\n");
        return AVERROR(EINVAL);
    }
    c->adaptionset_lang = xmlGetProp(adaptionset_node, "lang");

    return 0;
}

static int parse_manifest_adaptationset(AVFormatContext *s, const char *url,
                                        xmlNodePtr adaptionset_node,
                                        xmlNodePtr mpd_baseurl_node,
                                        xmlNodePtr period_baseurl_node,
                                        xmlNodePtr period_segmenttemplate_node,
                                        xmlNodePtr period_segmentlist_node)
{
    int ret = 0;
    DASHContext *c = s->priv_data;
    xmlNodePtr fragment_template_node = NULL;
    xmlNodePtr content_component_node = NULL;
    xmlNodePtr adaptionset_baseurl_node = NULL;
    xmlNodePtr adaptionset_segmentlist_node = NULL;
    xmlNodePtr adaptionset_supplementalproperty_node = NULL;
    xmlNodePtr node = NULL;

    ret = parse_manifest_adaptationset_attr(s, adaptionset_node);
    if (ret < 0)
        return ret;

    node = xmlFirstElementChild(adaptionset_node);
    while (node) {
        if (!av_strcasecmp(node->name, "SegmentTemplate")) {
            fragment_template_node = node;
        } else if (!av_strcasecmp(node->name, "ContentComponent")) {
            content_component_node = node;
        } else if (!av_strcasecmp(node->name, "BaseURL")) {
            adaptionset_baseurl_node = node;
        } else if (!av_strcasecmp(node->name, "SegmentList")) {
            adaptionset_segmentlist_node = node;
        } else if (!av_strcasecmp(node->name, "SupplementalProperty")) {
            adaptionset_supplementalproperty_node = node;
        } else if (!av_strcasecmp(node->name, "Representation")) {
            ret = parse_manifest_representation(s, url, node,
                                                adaptionset_node,
                                                mpd_baseurl_node,
                                                period_baseurl_node,
                                                period_segmenttemplate_node,
                                                period_segmentlist_node,
                                                fragment_template_node,
                                                content_component_node,
                                                adaptionset_baseurl_node,
                                                adaptionset_segmentlist_node,
                                                adaptionset_supplementalproperty_node);
            if (ret < 0)
                goto err;
        }
        node = xmlNextElementSibling(node);
    }

err:
    xmlFree(c->adaptionset_lang);
    c->adaptionset_lang = NULL;
    return ret;
}

static int parse_programinformation(AVFormatContext *s, xmlNodePtr node)
{
    xmlChar *val = NULL;

    node = xmlFirstElementChild(node);
    while (node) {
        if (!av_strcasecmp(node->name, "Title")) {
            val = xmlNodeGetContent(node);
            if (val) {
                av_dict_set(&s->metadata, "Title", val, 0);
            }
        } else if (!av_strcasecmp(node->name, "Source")) {
            val = xmlNodeGetContent(node);
            if (val) {
                av_dict_set(&s->metadata, "Source", val, 0);
            }
        } else if (!av_strcasecmp(node->name, "Copyright")) {
            val = xmlNodeGetContent(node);
            if (val) {
                av_dict_set(&s->metadata, "Copyright", val, 0);
            }
        }
        node = xmlNextElementSibling(node);
        xmlFree(val);
        val = NULL;
    }
    return 0;
}

/* The AdaptationSets of a Period into c->videos, c->audios and c->subtitles. */
static int parse_period(AVFormatContext *s, const char *url, xmlNodePtr period_node,
                        xmlNodePtr mpd_baseurl_node)
{
    xmlNodePtr period_baseurl_node = NULL;
    xmlNodePtr period_segmenttemplate_node = NULL;
    xmlNodePtr period_segmentlist_node = NULL;
    int ret = 0;

    for (xmlNodePtr node = xmlFirstElementChild(period_node); node; node = xmlNextElementSibling(node)) {
        if (!av_strcasecmp(node->name, "BaseURL")) {
            period_baseurl_node = node;
        } else if (!av_strcasecmp(node->name, "SegmentTemplate")) {
            period_segmenttemplate_node = node;
        } else if (!av_strcasecmp(node->name, "SegmentList")) {
            period_segmentlist_node = node;
        } else if (!av_strcasecmp(node->name, "AdaptationSet")) {
            ret = parse_manifest_adaptationset(s, url, node, mpd_baseurl_node, period_baseurl_node,
                                               period_segmenttemplate_node, period_segmentlist_node);
            if (ret == AVERROR(ENOMEM))
                return ret;
        }
    }
    return 0;
}

static int parse_manifest(AVFormatContext *s, const char *url, AVIOContext *in)
{
    DASHContext *c = s->priv_data;
    int ret = 0;
    int close_in = 0;
    AVBPrint buf;
    AVDictionary *opts = NULL;
    xmlDoc *doc = NULL;
    xmlNodePtr root_element = NULL;
    xmlNodePtr node = NULL;
    xmlNodePtr period_node = NULL;
    xmlNodePtr tmp_node = NULL;
    xmlNodePtr mpd_baseurl_node = NULL;
    xmlAttrPtr attr = NULL;
    char *val  = NULL;
    uint32_t period_duration_sec = 0;
    uint32_t period_start_sec = 0;
    /* every Period: its node, start and duration in ms (-1: not given) */
    struct period_info { xmlNodePtr node; int64_t start, duration; } *periods = NULL;
    int n_periods = 0;
    int64_t mpd_duration = 0;

    if (!in && c->http_persistent && ishttp((char *)url)) {
        /* manifest refresh: keep one connection open for all reloads */
        av_dict_set(&opts, "multiple_requests", "1", 0);
        ret = open_url(s, &c->mpd_pb, url, &c->avio_opts, opts, NULL);
        av_dict_free(&opts);
        if (ret < 0)
            return ret;
        in = c->mpd_pb;
    }

    if (!in) {
        close_in = 1;

        av_dict_copy(&opts, c->avio_opts, 0);
        ret = s->io_open(s, &in, url, AVIO_FLAG_READ, &opts);
        av_dict_free(&opts);
        if (ret < 0)
            return ret;
    }

    if (av_opt_get(in, "location", AV_OPT_SEARCH_CHILDREN, (uint8_t**)&c->base_url) < 0)
        c->base_url = av_strdup(url);
    if (!c->base_url) {
        if (close_in)
            ff_format_io_close(s, &in);
        return AVERROR(ENOMEM);
    }
    url = c->base_url;

    av_bprint_init(&buf, 0, INT_MAX); // xmlReadMemory uses integer bufsize

    if ((ret = avio_read_to_bprint(in, &buf, SIZE_MAX)) < 0 ||
        !avio_feof(in)) {
        av_log(s, AV_LOG_ERROR, "Unable to read to manifest '%s'\n", url);
        if (ret == 0)
            ret = AVERROR_INVALIDDATA;
    } else {
        c->playlist_load_time = get_current_time_in_sec();
        LIBXML_TEST_VERSION

        doc = xmlReadMemory(buf.str, buf.len, c->base_url, NULL, 0);
        root_element = xmlDocGetRootElement(doc);
        node = root_element;

        if (!node) {
            ret = AVERROR_INVALIDDATA;
            av_log(s, AV_LOG_ERROR, "Unable to parse '%s' - missing root node\n", url);
            goto cleanup;
        }

        if (node->type != XML_ELEMENT_NODE ||
            av_strcasecmp(node->name, "MPD")) {
            ret = AVERROR_INVALIDDATA;
            av_log(s, AV_LOG_ERROR, "Unable to parse '%s' - wrong root node name[%s] type[%d]\n", url, node->name, (int)node->type);
            goto cleanup;
        }

        val = xmlGetProp(node, "type");
        if (!val) {
            av_log(s, AV_LOG_ERROR, "Unable to parse '%s' - missing type attrib\n", url);
            ret = AVERROR_INVALIDDATA;
            goto cleanup;
        }
        /* also on a reload: a live presentation that has ended is
         * published as static, and is read to its end from then on */
        c->is_live = !av_strcasecmp(val, "dynamic");
        xmlFree(val);

        c->minimum_update_period = -1;

        attr = node->properties;
        while (attr) {
            val = xmlGetProp(node, attr->name);
            if (!val) {
                ret = AVERROR(ENOMEM);
                goto cleanup;
            }

            if (!av_strcasecmp(attr->name, "availabilityStartTime")) {
                c->availability_start_time = get_utc_date_time_insec(s, val);
                av_log(s, AV_LOG_TRACE, "c->availability_start_time = [%"PRId64"]\n", c->availability_start_time);
            } else if (!av_strcasecmp(attr->name, "availabilityEndTime")) {
                c->availability_end_time = get_utc_date_time_insec(s, val);
                av_log(s, AV_LOG_TRACE, "c->availability_end_time = [%"PRId64"]\n", c->availability_end_time);
            } else if (!av_strcasecmp(attr->name, "publishTime")) {
                c->publish_time = get_utc_date_time_insec(s, val);
                av_log(s, AV_LOG_TRACE, "c->publish_time = [%"PRId64"]\n", c->publish_time);
            } else if (!av_strcasecmp(attr->name, "minimumUpdatePeriod")) {
                c->minimum_update_period = get_duration_insec(s, val);
                av_log(s, AV_LOG_TRACE, "c->minimum_update_period = [%"PRId64"]\n", c->minimum_update_period);
            } else if (!av_strcasecmp(attr->name, "timeShiftBufferDepth")) {
                c->time_shift_buffer_depth = get_duration_insec(s, val);
                av_log(s, AV_LOG_TRACE, "c->time_shift_buffer_depth = [%"PRId64"]\n", c->time_shift_buffer_depth);
            } else if (!av_strcasecmp(attr->name, "minBufferTime")) {
                c->min_buffer_time = get_duration_insec(s, val);
                av_log(s, AV_LOG_TRACE, "c->min_buffer_time = [%"PRId64"]\n", c->min_buffer_time);
            } else if (!av_strcasecmp(attr->name, "suggestedPresentationDelay")) {
                c->suggested_presentation_delay = get_duration_insec(s, val);
                av_log(s, AV_LOG_TRACE, "c->suggested_presentation_delay = [%"PRId64"]\n", c->suggested_presentation_delay);
            } else if (!av_strcasecmp(attr->name, "mediaPresentationDuration")) {
                c->media_presentation_duration = get_duration_insec(s, val);
                av_log(s, AV_LOG_TRACE, "c->media_presentation_duration = [%"PRId64"]\n", c->media_presentation_duration);
            } else if (!av_strcasecmp(attr->name, "startover")) {
                c->is_startover = (av_strcasecmp(val, "1") == 0);
                av_log(s, AV_LOG_TRACE, "c->is_startover = [%d]\n", c->is_startover);
            }
            attr = attr->next;
            xmlFree(val);
        }

        tmp_node = find_child_node_by_name(node, "BaseURL");
        if (tmp_node) {
            mpd_baseurl_node = xmlCopyNode(tmp_node,1);
        } else {
            mpd_baseurl_node = xmlNewNode(NULL, "BaseURL");
        }

        /* One Period: the one with the longest duration, as before. Several
         * Periods: all of them (parse_period() for each). */
        mpd_duration = c->media_presentation_duration;
        /* the longest Period of this manifest: what an earlier one had (an
         * advert Period) must not be the bar for the Periods of a reload */
        c->period_duration = 0;
        node = xmlFirstElementChild(node);
        while (node) {
            if (!av_strcasecmp(node->name, "Period")) {
                struct period_info *grown;
                period_duration_sec = 0;
                period_start_sec = 0;
                grown = av_realloc_array(periods, n_periods + 1, sizeof(*periods));
                if (!grown) {
                    ret = AVERROR(ENOMEM);
                    goto cleanup;
                }
                periods = grown;
                periods[n_periods].node = node;
                periods[n_periods].start = -1;
                periods[n_periods].duration = -1;
                attr = node->properties;
                while (attr) {
                    val = xmlGetProp(node, attr->name);
                    if (!val) {
                        ret = AVERROR(ENOMEM);
                        goto cleanup;
                    }
                    if (!av_strcasecmp(attr->name, "duration")) {
                        period_duration_sec = get_duration_insec(s, val);
                        periods[n_periods].duration = get_duration_inms(val);
                    } else if (!av_strcasecmp(attr->name, "start")) {
                        period_start_sec    = get_duration_insec(s, val);
                        periods[n_periods].start = get_duration_inms(val);
                    }
                    attr = attr->next;
                    xmlFree(val);
                }
                n_periods++;
                if ((period_duration_sec) >= (c->period_duration)) {
                    period_node = node;
                    c->period_duration = period_duration_sec;
                    c->period_start = period_start_sec;
                    if (c->period_start > 0 && !c->is_live)
                        c->media_presentation_duration = c->period_duration;
                }
            } else if (!av_strcasecmp(node->name, "ProgramInformation")) {
                parse_programinformation(s, node);
            } else if (!av_strcasecmp(node->name, "cenc_decryption_key_url")) {
                /* the manifest takes priority over the option */
                val = xmlNodeGetContent(node);
                if (val && *val) {
                    size_t base_len = c->base_url ? strlen(c->base_url) : 0;
                    size_t val_len = strlen(val);
                    char *key_url;

                    if (!c->base_url || base_len >= INT_MAX ||
                        val_len >= INT_MAX - base_len - 1) {
                        xmlFree(val);
                        ret = AVERROR(ENOMEM);
                        goto cleanup;
                    }
                    key_url = av_malloc(base_len + val_len + 2);
                    if (!key_url) {
                        xmlFree(val);
                        ret = AVERROR(ENOMEM);
                        goto cleanup;
                    }
                    ret = ff_make_absolute_url(key_url, base_len + val_len + 2,
                                               c->base_url, val);
                    if (ret < 0) {
                        av_log(s, AV_LOG_ERROR, "Invalid manifest key URL '%s'\n", val);
                        av_free(key_url);
                        xmlFree(val);
                        goto cleanup;
                    }
                    av_free(c->cenc_decryption_key_url);
                    c->cenc_decryption_key_url = key_url;
                }
                xmlFree(val);
            }
            node = xmlNextElementSibling(node);
        }
        c->n_periods = n_periods;
        if (!period_node) {
            av_log(s, AV_LOG_ERROR, "Unable to parse '%s' - missing Period node\n", url);
            ret = AVERROR_INVALIDDATA;
            goto cleanup;
        }

        /* starts and durations (ISO/IEC 23009-1 5.3.2.1): a missing start
         * follows the previous Period, a missing duration ends at the next
         * Period or at the end of the presentation */
        for (int i = 0; i < n_periods; i++) {
            if (periods[i].start < 0)
                periods[i].start = !i ? 0 : periods[i - 1].duration >= 0 ?
                                   periods[i - 1].start + periods[i - 1].duration : -1;
            if (periods[i].start < 0) /* nothing to count from: right after the previous one */
                periods[i].start = periods[i - 1].start;
        }
        for (int i = 0; i < n_periods; i++) {
            if (periods[i].duration >= 0)
                continue;
            if (i + 1 < n_periods && periods[i + 1].start > periods[i].start)
                periods[i].duration = periods[i + 1].start - periods[i].start;
            else if (i + 1 == n_periods && !c->is_live && mpd_duration > 0)
                periods[i].duration = FFMAX(mpd_duration * 1000 - periods[i].start, 0);
        }

        if (n_periods > 1)
            c->multi_period = 1;
        if (!c->multi_period) {
            for (int i = 0; i < n_periods; i++) {
                if (periods[i].node == period_node) {
                    c->cur_period_start = periods[i].start;
                    c->cur_period_duration = periods[i].duration;
                }
            }
            parse_period(s, url, period_node, mpd_baseurl_node);
        } else {
            /* all Periods, the duration is the one of the presentation */
            c->media_presentation_duration = mpd_duration;
            if (!c->is_live && !mpd_duration && periods[n_periods - 1].duration >= 0)
                c->media_presentation_duration = (periods[n_periods - 1].start +
                                                  periods[n_periods - 1].duration + 999) / 1000;
            for (int i = 0; i < n_periods; i++) {
                struct period *p = av_mallocz(sizeof(*p));
                if (!p) {
                    ret = AVERROR(ENOMEM);
                    goto cleanup;
                }
                c->cur_period_start = periods[i].start;
                c->cur_period_duration = periods[i].duration;
                c->videoRepIdx = 0;
                c->audioRepIdx = 0;
                ret = parse_period(s, url, periods[i].node, mpd_baseurl_node);
                p->start = periods[i].start;
                p->duration = periods[i].duration;
                FFSWAP(int, p->n_videos, c->n_videos);
                FFSWAP(struct representation **, p->videos, c->videos);
                FFSWAP(int, p->n_audios, c->n_audios);
                FFSWAP(struct representation **, p->audios, c->audios);
                FFSWAP(int, p->n_subtitles, c->n_subtitles);
                FFSWAP(struct representation **, p->subtitles, c->subtitles);
                if (ret >= 0)
                    ret = av_dynarray_add_nofree(&c->period_list, &c->n_period_list, p);
                if (ret < 0) {
                    free_period(p);
                    goto cleanup;
                }
            }
            av_log(s, AV_LOG_VERBOSE, "manifest with %d periods\n", n_periods);
        }
cleanup:
        av_free(periods);
        /*free the document */
        xmlFreeDoc(doc);
        xmlCleanupParser();
        xmlFreeNode(mpd_baseurl_node);
    }

    av_bprint_finalize(&buf, NULL);
    if (close_in) {
        ff_format_io_close(s, &in);
    } else if (in && in == c->mpd_pb && (!avio_feof(in) || in->error)) {
        /* not read to its end - the connection cannot carry the next request */
        ff_format_io_close(s, &c->mpd_pb);
    }
    return ret;
}

static int64_t timeline_end_time(struct representation *pls)
{
    if (!pls->n_timelines || pls->fragment_timescale <= 0)
        return INT64_MAX;
    /* with a seq_no past the last segment this returns the end of the timeline */
    return av_rescale(get_segment_start_time_based_on_timeline(pls, 0xFFFFFFFF),
                      AV_TIME_BASE, pls->fragment_timescale);
}

/*
 * Distance to the live edge in seconds. Twice minBufferTime is not enough
 * for every packager: with minBufferTime="PT2S" (Sky) it leaves two to four
 * seconds, while 1.92 s segments are published in bursts up to 3.4 s apart.
 * The player then keeps catching up with the edge and the picture stalls.
 * Use at least suggestedPresentationDelay and LIVE_DELAY_MIN seconds; the
 * live_delay option overrides all of it.
 */
#define LIVE_DELAY_MIN 12

static int64_t live_delay(DASHContext *c)
{
    int64_t delay;

    if (c->live_delay > 0)
        return c->live_delay;
    delay = c->min_buffer_time > 0 ? 2 * c->min_buffer_time : 60;
    delay = FFMAX(delay, (int64_t)c->suggested_presentation_delay);
    return FFMAX(delay, LIVE_DELAY_MIN);
}

/*
 * All representations of a live stream have to start at the same media time.
 * Packagers do not publish all AdaptationSets at the same moment; the video
 * timeline can end a whole segment later than the audio timeline. Computing
 * the start from each representation's own edge then makes audio and video
 * start one segment apart, and because the manifest is refreshed while the
 * first representation is opened, later representations may even be
 * positioned against a newer manifest.
 *
 * Take the start once, from the oldest edge of all video and audio
 * representations, and use it for every representation.
 *
 * A window that is shorter than the delay must not put the start on its
 * oldest segments, which expire while they are opened: the start stays two
 * segment durations behind the beginning of every timeline (of the time
 * shift buffer, if the manifest gives its depth), and before the last
 * segment of every timeline, so that the selector finds a segment.
 */
static int64_t calc_common_live_start(DASHContext *c)
{
    int64_t edge = INT64_MAX;
    int64_t earliest = INT64_MIN;
    int64_t latest = INT64_MAX;
    int64_t delay = live_delay(c);
    int i;

    for (i = 0; i < c->n_videos + c->n_audios; i++) {
        struct representation *rep = i < c->n_videos ?
            c->videos[i] : c->audios[i - c->n_videos];
        int64_t end = timeline_end_time(rep);
        edge = FFMIN(edge, end);
        if (rep->n_timelines && rep->fragment_timescale > 0 &&
            rep->timelines[0]->duration > 0) {
            int64_t first = av_rescale(rep->timelines[0]->starttime,
                                      AV_TIME_BASE, rep->fragment_timescale);
            int64_t duration = av_rescale(rep->timelines[0]->duration,
                                         AV_TIME_BASE, rep->fragment_timescale);
            int64_t safe;
            if (c->time_shift_buffer_depth &&
                c->time_shift_buffer_depth <= INT64_MAX / AV_TIME_BASE)
                first = FFMAX(first, end - (int64_t)c->time_shift_buffer_depth * AV_TIME_BASE);
            safe = av_sat_add64(first, av_sat_add64(duration, duration));
            earliest = FFMAX(earliest, safe);
            /* The timeline selector advances past an exact segment boundary. */
            latest = FFMIN(latest, end -
                           av_rescale(rep->timelines[rep->n_timelines - 1]->duration,
                                      AV_TIME_BASE, rep->fragment_timescale) -
                           av_rescale_rnd(1, AV_TIME_BASE, rep->fragment_timescale, AV_ROUND_UP));
        }
    }

    if (edge == INT64_MAX)
        return AV_NOPTS_VALUE;
    return FFMIN(latest, FFMIN(edge - 1, FFMAX(edge - delay * AV_TIME_BASE, earliest)));
}

/* Distance to the live edge in seconds for segments of a fixed duration
 * that are counted from availabilityStartTime: the live_delay option, else
 * suggestedPresentationDelay, else four segment durations and at least the
 * delay of the SegmentTimeline case. The segment at the edge itself is not
 * published yet. */
static int64_t duration_live_delay(DASHContext *c, struct representation *pls)
{
    if (c->live_delay > 0)
        return c->live_delay;
    if (c->suggested_presentation_delay > 0)
        return c->suggested_presentation_delay;
    return FFMAX(live_delay(c), av_rescale_rnd(4, pls->fragment_duration,
                                              pls->fragment_timescale, AV_ROUND_UP));
}

/* Seconds of a live presentation since the start of the Period of pls:
 * a SegmentTemplate with a duration numbers its segments from there
 * (ISO/IEC 23009-1 5.3.9.5.3), startNumber being the first one. */
static int64_t live_elapsed(DASHContext *c, struct representation *pls)
{
    int64_t ms = av_gettime() / 1000 - c->availability_start_time * 1000 - pls->period_start;
    return ms >= 0 ? ms / 1000 : -((-ms + 999) / 1000);
}

static int64_t calc_cur_seg_no(AVFormatContext *s, struct representation *pls)
{
    DASHContext *c = s->priv_data;
    int64_t num = 0;
    int64_t start_time_offset = 0;

    if (c->is_live && !c->is_startover) {
        if (pls->n_fragments) {
            av_log(s, AV_LOG_TRACE, "in n_fragments mode\n");
            num = pls->first_seq_no;
        } else if (pls->n_timelines) {
            av_log(s, AV_LOG_TRACE, "in n_timelines mode\n");
            if (c->live_start_time == AV_NOPTS_VALUE)
                c->live_start_time = calc_common_live_start(c);
            if (c->live_start_time != AV_NOPTS_VALUE)
            {
                start_time_offset = av_rescale(c->live_start_time, pls->fragment_timescale, AV_TIME_BASE);
            }
            else if (c->min_buffer_time > 0)
            {
                start_time_offset = get_segment_start_time_based_on_timeline(pls, 0xFFFFFFFF) - (2 * c->min_buffer_time) * pls->fragment_timescale;
            }
            else
            {
                start_time_offset = get_segment_start_time_based_on_timeline(pls, 0xFFFFFFFF) - 60 * pls->fragment_timescale; // 60 seconds before end
            }
            num = calc_next_seg_no_from_timelines(pls, start_time_offset);
            if (num == -1)
                num = pls->first_seq_no;
        } else if (pls->fragment_duration){
            av_log(s, AV_LOG_TRACE, "in fragment_duration mode fragment_timescale = %"PRId64", presentation_timeoffset = %"PRId64"\n", pls->fragment_timescale, pls->presentation_timeoffset);
            if (pls->presentation_timeoffset) {
                num = pls->first_seq_no + ((live_elapsed(c, pls)) * pls->fragment_timescale) / pls->fragment_duration - c->min_buffer_time;
            } else if (c->publish_time > 0 && !c->availability_start_time) {
                if (c->min_buffer_time) {
                    num = pls->first_seq_no + (((c->publish_time + pls->fragment_duration) - c->suggested_presentation_delay) * pls->fragment_timescale) / pls->fragment_duration - c->min_buffer_time;
                } else {
                    num = pls->first_seq_no + (((c->publish_time - c->time_shift_buffer_depth + pls->fragment_duration) - c->suggested_presentation_delay) * pls->fragment_timescale) / pls->fragment_duration;
                }
            } else {
                int64_t elapsed = live_elapsed(c, pls);
                int64_t delay = duration_live_delay(c, pls);
                elapsed = elapsed > delay ? elapsed - delay : 0;
                num = pls->first_seq_no + av_rescale_rnd(elapsed, pls->fragment_timescale,
                                                       pls->fragment_duration, AV_ROUND_DOWN);
            }
        }
    } else {
        num = pls->first_seq_no;
    }
    return num;
}

static int64_t calc_min_seg_no(AVFormatContext *s, struct representation *pls)
{
    DASHContext *c = s->priv_data;
    int64_t num = 0;

    if (c->is_live && pls->fragment_duration) {
        av_log(s, AV_LOG_TRACE, "in live mode\n");
        num = pls->first_seq_no + (((live_elapsed(c, pls)) - c->time_shift_buffer_depth) * pls->fragment_timescale) / pls->fragment_duration;
    } else {
        num = pls->first_seq_no;
    }
    return num;
}

static int64_t calc_max_seg_no(struct representation *pls, DASHContext *c)
{
    int64_t num = 0;

    if (pls->n_fragments) {
        num = pls->first_seq_no + pls->n_fragments - 1;
    } else if (pls->n_timelines) {
        int i = 0;
        num = pls->first_seq_no + pls->n_timelines - 1;
        for (i = 0; i < pls->n_timelines; i++) {
            if (pls->timelines[i]->repeat == -1) {
                if (c->multi_period && pls->period_duration >= 0)
                    num = pls->timelines[i]->duration ? av_rescale(pls->period_duration, pls->fragment_timescale, pls->timelines[i]->duration * 1000) : pls->first_seq_no;
                else
                    num = pls->timelines[i]->duration ? av_rescale(c->period_duration, pls->fragment_timescale, pls->timelines[i]->duration) : pls->first_seq_no;
            } else {
                num += pls->timelines[i]->repeat;
            }
        }
    } else if (c->is_live && pls->fragment_duration) {
        /* The newest segment that is complete. The segment the clock is in
         * is still being produced: it is there when its duration has
         * passed, a request before that is answered with 404. */
        num = pls->first_seq_no + (((live_elapsed(c, pls))) * pls->fragment_timescale)  / pls->fragment_duration - 1;
        /* a Period that has ended: its last segment */
        if (c->multi_period && pls->period_duration >= 0)
            num = FFMIN(num, pls->first_seq_no - 1 +
                        av_rescale_rnd(pls->period_duration, pls->fragment_timescale,
                                       pls->fragment_duration * 1000, AV_ROUND_UP));
    } else if (pls->fragment_duration) {
        if (c->multi_period && pls->period_duration >= 0)
            num = pls->first_seq_no - 1 +
                  av_rescale_rnd(pls->period_duration, pls->fragment_timescale,
                                 pls->fragment_duration * 1000, AV_ROUND_UP);
        else
            num = pls->first_seq_no + av_rescale_rnd(1, c->media_presentation_duration * pls->fragment_timescale, pls->fragment_duration, AV_ROUND_UP);
    }

    return num;
}

static void move_timelines(struct representation *rep_src, struct representation *rep_dest, DASHContext *c)
{
    if (rep_dest && rep_src ) {
        free_timelines_list(rep_dest);
        rep_dest->timelines    = rep_src->timelines;
        rep_dest->n_timelines  = rep_src->n_timelines;
        rep_dest->first_seq_no = rep_src->first_seq_no;
        rep_dest->last_seq_no = calc_max_seg_no(rep_dest, c);
        rep_src->timelines = NULL;
        rep_src->n_timelines = 0;
        rep_dest->cur_seq_no = rep_src->cur_seq_no;
    }
}

static void move_segments(struct representation *rep_src, struct representation *rep_dest, DASHContext *c)
{
    if (rep_dest && rep_src ) {
        free_fragment_list(rep_dest);
        if (rep_src->start_number > (rep_dest->start_number + rep_dest->n_fragments))
            rep_dest->cur_seq_no = 0;
        else {
            rep_dest->cur_seq_no += rep_src->start_number - rep_dest->start_number;
            if (rep_dest->cur_seq_no < 0)
                rep_dest->cur_seq_no = 0;
        }
        rep_dest->fragments    = rep_src->fragments;
        rep_dest->n_fragments  = rep_src->n_fragments;
        rep_dest->parent  = rep_src->parent;
        rep_dest->last_seq_no = calc_max_seg_no(rep_dest, c);
        rep_src->fragments = NULL;
        rep_src->n_fragments = 0;
    }
}


/* Position of a representation after a manifest reload (SegmentTimeline).
 * cur_seq_no is an absolute segment number (first_seq_no + index).
 * $Number$ templates: the number stays valid, keep it; falling out of the
 * window is handled later in get_current_fragment().
 * Other templates: map via media time, old segment -> time -> new segment.
 * In 9.0.2 get_segment_start_time_based_on_timeline() takes and
 * calc_next_seg_no_from_timelines() returns absolute segment numbers. */
static int64_t refreshed_seq_no(DASHContext *c, struct representation *old, struct representation *neu)
{
    int64_t seq_no, t;

    if (old->url_template && av_stristr(old->url_template, "$Number"))
        return old->cur_seq_no;

    seq_no = FFMAX(old->cur_seq_no, old->first_seq_no);
    t = get_segment_start_time_based_on_timeline(old, seq_no);
    seq_no = calc_next_seg_no_from_timelines(neu, t - 1);
    if (seq_no < 0) /* not published yet: the next segment after the new timeline */
        seq_no = calc_max_seg_no(neu, c) + 1;
    return seq_no;
}

/* A live SegmentTemplate with a duration whose refreshed manifest names
 * another current Period (ad break, programme change): once the next
 * segment of rep_dest lies at or after the start of that Period, rep_dest
 * goes on with the template, numbers and initialization section of
 * rep_src. Before that it stays in its Period; a later refresh switches. */
static void move_period(struct representation *rep_src, struct representation *rep_dest, DASHContext *c)
{
    int64_t next, start, num;
    const char *old_init, *new_init;

    if (rep_src->period_start == rep_dest->period_start ||
        rep_src->fragment_duration <= 0 || rep_src->fragment_timescale <= 0 ||
        rep_dest->fragment_duration <= 0 || rep_dest->fragment_timescale <= 0)
        return;
    /* media time of the next segment and the start of the new Period, in AV_TIME_BASE */
    next = rep_dest->period_start * 1000 +
           av_rescale(FFMAX(rep_dest->cur_seq_no - rep_dest->first_seq_no, 0),
                      rep_dest->fragment_duration * AV_TIME_BASE, rep_dest->fragment_timescale);
    start = rep_src->period_start * 1000;
    if (next < start)
        return;
    num = rep_src->first_seq_no + av_rescale(next - start, rep_src->fragment_timescale,
                                             rep_src->fragment_duration * AV_TIME_BASE);

    old_init = rep_dest->init_section ? rep_dest->init_section->url : NULL;
    new_init = rep_src->init_section ? rep_src->init_section->url : NULL;
    if (!old_init != !new_init || (old_init && strcmp(old_init, new_init))) {
        /* another initialization section: read it before the next segment */
        av_freep(&rep_dest->init_sec_buf);
        rep_dest->init_sec_buf_size = 0;
        rep_dest->init_sec_data_len = 0;
        rep_dest->init_sec_buf_read_offset = 0;
    }
    FFSWAP(char *, rep_dest->url_template, rep_src->url_template);
    FFSWAP(struct fragment *, rep_dest->init_section, rep_src->init_section);
    av_log(rep_dest->parent, AV_LOG_VERBOSE,
           "new period from %"PRId64" ms: segment %"PRId64" -> %"PRId64"\n",
           rep_src->period_start, rep_dest->cur_seq_no, num);
    rep_dest->first_seq_no = rep_src->first_seq_no;
    rep_dest->start_number = rep_src->start_number;
    rep_dest->presentation_timeoffset = rep_src->presentation_timeoffset;
    rep_dest->fragment_duration = rep_src->fragment_duration;
    rep_dest->fragment_timescale = rep_src->fragment_timescale;
    rep_dest->period_start = rep_src->period_start;
    rep_dest->period_duration = rep_src->period_duration;
    rep_dest->cur_seq_no = num;
}

/*
 * Manifests with several Periods (c->multi_period): a static one is read
 * from its first Period to its last, a live one goes on into the next
 * Period when the one it reads has ended. The representations that are
 * read (c->videos, c->audios, c->subtitles) stay the same; for each Period
 * they take the segments of the representation of that Period that matches
 * them (match_rep()). The timestamps of the packets are shifted to the
 * presentation time (ISO/IEC 23009-1 5.3.9.6: Period start plus media time
 * minus presentationTimeOffset), relative to the Period read first, so that
 * they run on across the Periods.
 */

/* presentation time minus media time of the Period of pls, in AV_TIME_BASE */
static int64_t rep_part_offset(const struct representation *pls)
{
    int64_t pto = pls->fragment_timescale > 0 ?
                  av_rescale(pls->presentation_timeoffset, AV_TIME_BASE, pls->fragment_timescale) : 0;
    return av_sat_sub64(pls->period_start * 1000, pto);
}

/* IDs may be reused by an unrelated audio or subtitle language. */
static int matches_track(const struct representation *a, const struct representation *b)
{
    if (a->type == AVMEDIA_TYPE_VIDEO)
        return 1;
    if (!!a->match_lang != !!b->lang ||
        (a->match_lang && av_strcasecmp(a->match_lang, b->lang)))
        return 0;
    if (!!a->match_role != !!b->role ||
        (a->match_role && av_strcasecmp(a->match_role, b->role)))
        return 0;
    return 1;
}

static int same_identity(const struct representation *a, const struct representation *b)
{
    if (a->type != b->type)
        return 0;
    if (a->type == AVMEDIA_TYPE_VIDEO)
        return 1;
    return !!a->lang == !!b->lang &&
           (!a->lang || !av_strcasecmp(a->lang, b->lang)) &&
           !!a->role == !!b->role &&
           (!a->role || !av_strcasecmp(a->role, b->role));
}

static int representation_rank(struct representation **reps, int n, int index)
{
    int rank = 0;
    for (int i = 0; i < n; i++) {
        if (same_identity(reps[index], reps[i]) &&
            (reps[i]->bandwidth < reps[index]->bandwidth ||
             (reps[i]->bandwidth == reps[index]->bandwidth && i < index)))
            rank++;
    }
    return rank;
}

static enum AVCodecID manifest_codec_id(const struct representation *rep);
static int new_manifest_stream(AVFormatContext *s, struct representation *rep);

static enum AVCodecID representation_codec_id(const struct representation *rep)
{
    enum AVCodecID id = manifest_codec_id(rep);
    if (id == AV_CODEC_ID_NONE && rep->nb_assoc_stream && rep->assoc_stream[0])
        id = rep->assoc_stream[0]->codecpar->codec_id;
    return id;
}

static int same_string(const char *a, const char *b)
{
    return (!a && !b) || (a && b && !strcmp(a, b));
}

static void period_representations(struct period *p, enum AVMediaType type,
                                   struct representation ***reps, int *n, int *slot)
{
    switch (type) {
    case AVMEDIA_TYPE_VIDEO:    *reps = p->videos;    *n = p->n_videos;    *slot = 0; break;
    case AVMEDIA_TYPE_AUDIO:    *reps = p->audios;    *n = p->n_audios;    *slot = 1; break;
    case AVMEDIA_TYPE_SUBTITLE: *reps = p->subtitles; *n = p->n_subtitles; *slot = 2; break;
    default: *reps = NULL; *n = 0; *slot = -1; break;
    }
}

/* Bind all tracks together so codec preference cannot map two tracks to one
 * representation. Keep the binding for the Period even as readers advance. */
static void map_period_tracks(struct period *p, struct period *old,
                              enum AVMediaType type,
                              struct representation **tracks, int n_tracks)
{
    struct representation **reps, **old_reps = NULL;
    int n, slot, old_n = 0, old_slot = -1;

    period_representations(p, type, &reps, &n, &slot);
    if (slot < 0 || p->mapped[slot])
        return;
    if (old)
        period_representations(old, type, &old_reps, &old_n, &old_slot);
    for (int i = 0; i < n; i++)
        reps[i]->track_rank = -1;

    /* Preserve bindings for unchanged representations across live refreshes. */
    if (old && old_slot >= 0 && old->mapped[old_slot]) {
        for (int i = 0; i < n; i++) {
            for (int j = 0; j < old_n; j++) {
                int used = 0;
                if (!same_identity(reps[i], old_reps[j]) ||
                    reps[i]->bandwidth != old_reps[j]->bandwidth ||
                    !same_string(reps[i]->id, old_reps[j]->id) ||
                    !same_string(reps[i]->codecs, old_reps[j]->codecs))
                    continue;
                for (int k = 0; k < i; k++)
                    if (same_identity(reps[i], reps[k]) &&
                        reps[k]->track_rank == old_reps[j]->track_rank)
                        used = 1;
                if (!used) {
                    reps[i]->track_rank = old_reps[j]->track_rank;
                    break;
                }
            }
        }
    }

    /* Reserve compatible codecs first; only then pair the remaining tracks. */
    for (int compatible = 1; compatible >= 0; compatible--) {
        for (int i = 0; i < n_tracks; i++) {
            struct representation *track = tracks[i];
            enum AVCodecID codec = representation_codec_id(track);
            int best = -1, already_mapped = 0;
            int64_t best_delta = INT64_MAX;
            for (int j = 0; j < n; j++)
                if (matches_track(track, reps[j]) &&
                    reps[j]->track_rank == track->track_rank)
                    already_mapped = 1;
            if (already_mapped)
                continue;
            for (int j = 0; j < n; j++) {
                int64_t delta;
                if (reps[j]->track_rank >= 0 || !matches_track(track, reps[j]))
                    continue;
                if (compatible && (codec == AV_CODEC_ID_NONE ||
                                   codec != representation_codec_id(reps[j])))
                    continue;
                delta = FFABS((int64_t)track->bandwidth - reps[j]->bandwidth);
                if (delta < best_delta) {
                    best = j;
                    best_delta = delta;
                }
            }
            if (best >= 0)
                reps[best]->track_rank = track->track_rank;
        }
    }
    for (int i = 0; i < n; i++) {
        int rank = 0, used;
        if (reps[i]->track_rank >= 0)
            continue;
        do {
            used = 0;
            for (int j = 0; j < n_tracks; j++)
                if (matches_track(tracks[j], reps[i]) && tracks[j]->track_rank == rank)
                    used = 1;
            for (int j = 0; j < n; j++)
                if (same_identity(reps[i], reps[j]) && reps[j]->track_rank == rank)
                    used = 1;
            if (used)
                rank++;
        } while (used);
        reps[i]->track_rank = rank;
    }
    p->mapped[slot] = 1;
}

static struct representation *match_rep(struct period *p, const struct representation *pls,
                                        struct representation **tracks, int n_tracks)
{
    struct representation **reps = NULL;
    int n = 0, slot;

    period_representations(p, pls->type, &reps, &n, &slot);
    map_period_tracks(p, NULL, pls->type, tracks, n_tracks);
    for (int i = 0; i < n; i++) {
        if (matches_track(pls, reps[i]) &&
            reps[i]->track_rank == pls->track_rank)
            return reps[i];
    }
    return NULL;
}

static struct representation *match_context_rep(DASHContext *c, struct period *p,
                                                const struct representation *pls)
{
    switch (pls->type) {
    case AVMEDIA_TYPE_VIDEO:    return match_rep(p, pls, c->videos, c->n_videos);
    case AVMEDIA_TYPE_AUDIO:    return match_rep(p, pls, c->audios, c->n_audios);
    case AVMEDIA_TYPE_SUBTITLE: return match_rep(p, pls, c->subtitles, c->n_subtitles);
    default: return NULL;
    }
}

static struct period *period_at(DASHContext *c, int64_t start)
{
    for (int i = 0; i < c->n_period_list; i++)
        if (c->period_list[i]->start == start)
            return c->period_list[i];
    return NULL;
}

/* the representation for pls in the first Period after the one it reads */
static struct representation *next_part_rep(DASHContext *c, const struct representation *pls)
{
    struct period *next = NULL;

    if (!c->multi_period)
        return NULL;
    for (int i = 0; i < c->n_period_list; i++) {
        struct period *p = c->period_list[i];
        if (p->start <= pls->period_start || (next && p->start >= next->start))
            continue;
        next = p;
    }
    return next ? match_context_rep(c, next, pls) : NULL;
}

static struct fragment *dup_fragment(const struct fragment *src)
{
    struct fragment *seg = av_memdup(src, sizeof(*src));

    if (!seg)
        return NULL;
    seg->url = NULL;
    if (src->url && !(seg->url = av_strdup(src->url)))
        av_freep(&seg);
    return seg;
}

/* The segments of src, a representation of another Period, for dest. */
static int load_part(DASHContext *c, struct representation *dest, const struct representation *src)
{
    char *url_template = NULL;
    char *id = NULL, *lang = NULL, *role = NULL, *codecs = NULL;
    char *cenc_pssh = NULL, *cenc_kid = NULL;
    char *cenc_decryption_key = NULL, *cenc_decryption_keys = NULL;
    struct fragment *init = NULL, **fragments = NULL;
    struct timeline **timelines = NULL;
    int n_fragments = 0, n_timelines = 0, same_init, i;

    if (src->url_template && !(url_template = av_strdup(src->url_template)))
        goto fail;
    if (src->id && !(id = av_strdup(src->id)))
        goto fail;
    if (src->lang && !(lang = av_strdup(src->lang)))
        goto fail;
    if (src->role && !(role = av_strdup(src->role)))
        goto fail;
    if (src->codecs && !(codecs = av_strdup(src->codecs)))
        goto fail;
    if (src->cenc_pssh && !(cenc_pssh = av_strdup(src->cenc_pssh)))
        goto fail;
    if (src->cenc_kid && !(cenc_kid = av_strdup(src->cenc_kid)))
        goto fail;
    if (src->cenc_decryption_key &&
        !(cenc_decryption_key = av_strdup(src->cenc_decryption_key)))
        goto fail;
    if (src->cenc_decryption_keys &&
        !(cenc_decryption_keys = av_strdup(src->cenc_decryption_keys)))
        goto fail;
    if (src->init_section && !(init = dup_fragment(src->init_section)))
        goto fail;
    for (i = 0; i < src->n_fragments; i++) {
        struct fragment *seg = dup_fragment(src->fragments[i]);
        if (!seg || av_dynarray_add_nofree(&fragments, &n_fragments, seg) < 0) {
            free_fragment(&seg);
            goto fail;
        }
    }
    for (i = 0; i < src->n_timelines; i++) {
        struct timeline *tl = av_memdup(src->timelines[i], sizeof(*tl));
        if (!tl || av_dynarray_add_nofree(&timelines, &n_timelines, tl) < 0) {
            av_free(tl);
            goto fail;
        }
    }

    same_init = !dest->init_section == !init &&
                (!init || (!dest->init_section->url == !init->url &&
                           (!init->url || !strcmp(dest->init_section->url, init->url)) &&
                           dest->init_section->url_offset == init->url_offset &&
                           dest->init_section->size == init->size));
    av_freep(&dest->url_template);
    av_freep(&dest->id);
    av_freep(&dest->lang);
    av_freep(&dest->role);
    av_freep(&dest->codecs);
    av_freep(&dest->cenc_pssh);
    av_freep(&dest->cenc_kid);
    av_freep(&dest->cenc_decryption_key);
    av_freep(&dest->cenc_decryption_keys);
    free_fragment(&dest->init_section);
    free_fragment_list(dest);
    free_timelines_list(dest);
    dest->url_template = url_template;
    dest->id = id;
    dest->lang = lang;
    dest->role = role;
    dest->codecs = codecs;
    dest->bandwidth = src->bandwidth;
    dest->framerate = src->framerate;
    dest->width = src->width;
    dest->height = src->height;
    dest->sample_rate = src->sample_rate;
    dest->channels = src->channels;
    dest->cenc_pssh = cenc_pssh;
    dest->cenc_kid = cenc_kid;
    dest->cenc_decryption_key = cenc_decryption_key;
    dest->cenc_decryption_keys = cenc_decryption_keys;
    dest->init_section = init;
    dest->fragments    = fragments;
    dest->n_fragments  = n_fragments;
    dest->timelines    = timelines;
    dest->n_timelines  = n_timelines;
    if (!same_init) {
        /* another initialization section: read it before the next segment */
        av_freep(&dest->init_sec_buf);
        dest->init_sec_buf_size = 0;
        dest->init_sec_data_len = 0;
        dest->init_sec_buf_read_offset = 0;
    }
    dest->first_seq_no            = src->first_seq_no;
    dest->start_number            = src->start_number;
    dest->fragment_duration       = src->fragment_duration;
    dest->fragment_timescale      = src->fragment_timescale;
    dest->presentation_timeoffset = src->presentation_timeoffset;
    dest->period_start            = src->period_start;
    dest->period_duration         = src->period_duration;
    dest->last_seq_no             = src->last_seq_no ? src->last_seq_no : calc_max_seg_no(dest, c);
    dest->part_offset             = rep_part_offset(dest);
    dest->part_checked            = 0;
    return 0;

fail:
    av_free(url_template);
    av_free(id);
    av_free(lang);
    av_free(role);
    av_free(codecs);
    av_free(cenc_pssh);
    av_free(cenc_kid);
    av_free(cenc_decryption_key);
    av_free(cenc_decryption_keys);
    free_fragment(&init);
    for (i = 0; i < n_fragments; i++)
        free_fragment(&fragments[i]);
    av_free(fragments);
    for (i = 0; i < n_timelines; i++)
        av_free(timelines[i]);
    av_free(timelines);
    return AVERROR(ENOMEM);
}

/* A representation to read, made from one of a Period. */
static struct representation *clone_rep(DASHContext *c, const struct representation *src)
{
    struct representation *rep = av_mallocz(sizeof(*rep));

    if (!rep)
        return NULL;
    rep->parent    = src->parent;
    rep->type      = src->type;
    rep->bandwidth = src->bandwidth;
    rep->framerate = src->framerate;
    rep->first_pts = src->first_pts;
#define DUP_STR(dst, s) if ((s) && !(rep->dst = av_strdup(s))) goto fail
    DUP_STR(id, src->id);
    DUP_STR(lang, src->lang);
    DUP_STR(role, src->role);
    DUP_STR(match_id, src->id);
    DUP_STR(match_lang, src->lang);
    DUP_STR(match_role, src->role);
    DUP_STR(dependencyid, src->dependencyid);
    DUP_STR(codecs, src->codecs);
#undef DUP_STR
    if (load_part(c, rep, src) < 0)
        goto fail;
    return rep;
fail:
    free_representation(rep);
    return NULL;
}

/* the segment of the SegmentTimeline of pls that holds media time t; the
 * first one before it, the one after the last behind it */
static int64_t timeline_seq_at(const struct representation *pls, int64_t t)
{
    int64_t start = 0, num = 0;

    for (int i = 0; i < pls->n_timelines; i++) {
        const struct timeline *tl = pls->timelines[i];
        int64_t count;
        if (tl->starttime > 0)
            start = tl->starttime;
        if (tl->duration <= 0)
            continue;
        if (t < start)
            break;
        if (tl->repeat < 0)
            return pls->first_seq_no + num + (t - start) / tl->duration;
        count = FFMIN(tl->repeat, INT_MAX) + 1;
        if ((t - start) / tl->duration < count)
            return pls->first_seq_no + num + (t - start) / tl->duration;
        start += count * tl->duration;
        num   += count;
    }
    return pls->first_seq_no + num;
}

/* the segment of the Period of pls at presentation time t (ms) */
static int64_t part_seq_at(const struct representation *pls, int64_t t)
{
    int64_t rel = FFMAX(av_sat_sub64(t, pls->period_start), 0);
    int64_t ts  = pls->fragment_timescale;

    if (pls->n_fragments) {
        if (pls->fragment_duration > 0 && ts > 0)
            return FFMIN(av_rescale_rnd(rel, ts, pls->fragment_duration * 1000, AV_ROUND_DOWN),
                         pls->n_fragments - 1);
        return 0;
    }
    if (pls->n_timelines && ts > 0)
        return timeline_seq_at(pls, av_sat_add64(pls->presentation_timeoffset,
                                                 av_rescale(rel, ts, 1000)));
    if (pls->fragment_duration > 0 && ts > 0)
        return pls->first_seq_no + av_rescale_rnd(rel, ts, pls->fragment_duration * 1000, AV_ROUND_DOWN);
    return pls->first_seq_no;
}

/* Live: the presentation time (ms) to start at, INT64_MIN for the oldest
 * segment; startover starts at the beginning of the time shift buffer. */
static int64_t live_target(DASHContext *c)
{
    int64_t now = av_gettime() / 1000 - c->availability_start_time * 1000;

    if (c->is_startover)
        return c->time_shift_buffer_depth > 0 ?
               now - c->time_shift_buffer_depth * 1000 + 4000 : INT64_MIN;
    return now - live_delay(c) * 1000;
}

/* The Period to start in: the first one of a static manifest; of a live
 * one the last one that has begun by the start time. */
static struct period *start_period(DASHContext *c)
{
    struct period *found = NULL;
    int64_t target = c->is_live ? live_target(c) : INT64_MIN;

    for (int i = 0; i < c->n_period_list; i++) {
        struct period *p = c->period_list[i];
        if (!p->n_videos && !p->n_audios && !p->n_subtitles)
            continue;
        if (!found || (c->is_live && p->start <= target))
            found = p;
    }
    return found;
}

/* The first segment to read of a manifest with several Periods. In the
 * newest Period of a live one as with a single Period, before it at the
 * start time. */
static int64_t multi_start_seq_no(AVFormatContext *s, struct representation *pls)
{
    DASHContext *c = s->priv_data;

    if (!c->is_live)
        return pls->n_fragments ? 0 : pls->first_seq_no;
    if (!c->is_startover && !next_part_rep(c, pls))
        return calc_cur_seg_no(s, pls);
    return part_seq_at(pls, live_target(c));
}

/* Go on with the next Period: 1 if there is one, 0 if not. */
static int switch_to_next_part(struct representation *pls)
{
    DASHContext *c = pls->parent->priv_data;
    struct representation *src = next_part_rep(c, pls);
    int ret;

    if (!src)
        return 0;
    /* live: a Period that is announced before it begins is not there yet,
     * and the last segments of the one before may still come */
    if (c->is_live && av_gettime() / 1000 - c->availability_start_time * 1000 < src->period_start + 4000)
        return 0;
    ret = load_part(c, pls, src);
    if (ret < 0)
        return ret;
    pls->cur_seq_no = pls->n_fragments ? 0 : pls->first_seq_no;
    av_log(pls->parent, AV_LOG_VERBOSE, "stream_index %d: next period from %"PRId64" ms, segment %"PRId64"\n",
           pls->stream_index, pls->period_start, pls->cur_seq_no);
    return 1;
}

/* After a reload of a manifest with several Periods: each representation
 * takes the segments of its Period from the new manifest. */
static void update_parts(DASHContext *c, struct representation **reps, int n)
{
    for (int i = 0; i < n; i++) {
        struct representation *rep = reps[i], *src;
        struct period *p = period_at(c, rep->period_start);

        if (!p || !(src = match_rep(p, rep, reps, n)))
            continue; /* its Period has left the manifest: it reads on to its end */
        rep->period_duration = p->duration;
        if (rep->n_timelines && src->n_timelines && rep->fragment_timescale > 0) {
            src->cur_seq_no = refreshed_seq_no(c, rep, src);
            if (src->cur_seq_no >= 0)
                move_timelines(src, rep, c);
        } else if (rep->n_fragments && src->n_fragments) {
            move_segments(src, rep, c);
        }
    }
}

static int single_catalog_changed(struct representation **old, int n_old,
                                  struct representation **neu, int n_new)
{
    if (n_old != n_new)
        return 1;
    for (int i = 0; i < n_old; i++)
        if (!same_identity(old[i], neu[i]) ||
            old[i]->bandwidth != neu[i]->bandwidth ||
            !!old[i]->id != !!neu[i]->id ||
            (old[i]->id && strcmp(old[i]->id, neu[i]->id)) ||
            !!old[i]->codecs != !!neu[i]->codecs ||
            (old[i]->codecs && strcmp(old[i]->codecs, neu[i]->codecs)))
            return 1;
    return 0;
}

static int refresh_manifest(AVFormatContext *s)
{
    int ret = 0, i;
    DASHContext *c = s->priv_data;
    // save current context
    int n_videos = c->n_videos;
    struct representation **videos = c->videos;
    int n_audios = c->n_audios;
    struct representation **audios = c->audios;
    int n_subtitles = c->n_subtitles;
    struct representation **subtitles = c->subtitles;
    char *base_url = c->base_url;
    int was_live = c->is_live;
    int64_t minimum_update_period = c->minimum_update_period;
    int n_period_list = c->n_period_list;
    struct period **period_list = c->period_list;

    uint64_t cur_time = get_current_time_in_sec();
//    uint64_t publish_time = c->publish_time > 0 ? c->publish_time : c->playlist_load_time;
    uint64_t publish_time = c->playlist_load_time;
    /* -1: the manifest has no minimumUpdatePeriod (counts as 0 here) */
    uint64_t update_period = FFMAX(minimum_update_period, 0);

    if ( publish_time > 0 && (publish_time + update_period) >= cur_time) {
        av_log(s, AV_LOG_TRACE, "Manifest refresh not needed - current one is still %"PRIu64"s valid\n", (publish_time + update_period) - cur_time);
        /* > 0: manifest was not reloaded (callers counting reloads use this) */
        return 1;
    }

    c->base_url = NULL;
    c->n_videos = 0;
    c->videos = NULL;
    c->n_audios = 0;
    c->audios = NULL;
    c->n_subtitles = 0;
    c->subtitles = NULL;
    c->audioRepIdx = 0;
    c->videoRepIdx = 0;
    c->minimum_update_period = -1;
    c->period_list = NULL;
    c->n_period_list = 0;
    ret = parse_manifest(s, s->url, NULL);
    if (ret)
        goto finish;

    if (!c->multi_period &&
        (single_catalog_changed(videos, n_videos, c->videos, c->n_videos) ||
         single_catalog_changed(audios, n_audios, c->audios, c->n_audios) ||
         single_catalog_changed(subtitles, n_subtitles, c->subtitles, c->n_subtitles))) {
        struct period *p = av_mallocz(sizeof(*p));
        if (!p) {
            ret = AVERROR(ENOMEM);
            goto finish;
        }
        p->start = c->cur_period_start;
        p->duration = c->cur_period_duration;
        p->videos = c->videos; p->n_videos = c->n_videos;
        p->audios = c->audios; p->n_audios = c->n_audios;
        p->subtitles = c->subtitles; p->n_subtitles = c->n_subtitles;
        c->videos = c->audios = c->subtitles = NULL;
        c->n_videos = c->n_audios = c->n_subtitles = 0;
        ret = av_dynarray_add_nofree(&c->period_list, &c->n_period_list, p);
        if (ret < 0) {
            free_period(p);
            goto finish;
        }
        c->multi_period = 1;
    }

    if (c->multi_period) {
        /* several Periods (now or before): the new manifest is in
         * c->period_list, the representations that are read stay */
        for (i = 0; i < c->n_period_list; i++) {
            struct period *p = c->period_list[i], *old = NULL;
            for (int j = 0; j < n_period_list; j++)
                if (period_list[j]->start == p->start) {
                    old = period_list[j];
                    break;
                }
            if (old) {
                if (old->mapped[0])
                    map_period_tracks(p, old, AVMEDIA_TYPE_VIDEO, videos, n_videos);
                if (old->mapped[1])
                    map_period_tracks(p, old, AVMEDIA_TYPE_AUDIO, audios, n_audios);
                if (old->mapped[2])
                    map_period_tracks(p, old, AVMEDIA_TYPE_SUBTITLE, subtitles, n_subtitles);
            }
        }
        update_parts(c, videos, n_videos);
        update_parts(c, audios, n_audios);
        update_parts(c, subtitles, n_subtitles);
        if (was_live && !c->is_live) {
            /* ended: the last segment of each Period is known now */
            struct representation **lists[] = { videos, audios, subtitles };
            int counts[] = { n_videos, n_audios, n_subtitles };
            for (int l = 0; l < 3; l++)
                for (i = 0; i < counts[l]; i++)
                    lists[l][i]->last_seq_no = calc_max_seg_no(lists[l][i], c);
        }
        free_period_list(&period_list, &n_period_list);
        goto finish;
    }

    if (c->n_videos != n_videos) {
        av_log(c, AV_LOG_ERROR,
               "new manifest has mismatched no. of video representations, %d -> %d\n",
               n_videos, c->n_videos);
        return AVERROR_INVALIDDATA;
    }
    if (c->n_audios != n_audios) {
        av_log(c, AV_LOG_ERROR,
               "new manifest has mismatched no. of audio representations, %d -> %d\n",
               n_audios, c->n_audios);
        return AVERROR_INVALIDDATA;
    }
    if (c->n_subtitles != n_subtitles) {
        av_log(c, AV_LOG_ERROR,
               "new manifest has mismatched no. of subtitles representations, %d -> %d\n",
               n_subtitles, c->n_subtitles);
        return AVERROR_INVALIDDATA;
    }

    for (i = 0; i < n_videos; i++) {
        struct representation *cur_video = videos[i];
        struct representation *ccur_video = c->videos[i];
        if (cur_video->timelines && cur_video->fragment_timescale > 0) {
            ccur_video->cur_seq_no = refreshed_seq_no(c, cur_video, ccur_video);

            if (ccur_video->cur_seq_no >= 0) {
                move_timelines(ccur_video, cur_video, c);
            }
        }
        if (cur_video->fragments) {
            move_segments(ccur_video, cur_video, c);
        }
        if (!cur_video->timelines && !cur_video->fragments)
            move_period(ccur_video, cur_video, c);
    }
    for (i = 0; i < n_audios; i++) {
        struct representation *cur_audio = audios[i];
        struct representation *ccur_audio = c->audios[i];
        if (cur_audio->timelines && cur_audio->fragment_timescale > 0) {
            ccur_audio->cur_seq_no = refreshed_seq_no(c, cur_audio, ccur_audio);

            if (ccur_audio->cur_seq_no >= 0) {
                move_timelines(ccur_audio, cur_audio, c);
            }
        }
        if (cur_audio->fragments) {
            move_segments(ccur_audio, cur_audio, c);
        }
        if (!cur_audio->timelines && !cur_audio->fragments)
            move_period(ccur_audio, cur_audio, c);
    }

    for (i = 0; i < n_subtitles; i++) {
        struct representation *cur_subtitle = subtitles[i];
        struct representation *ccur_subtitle = c->subtitles[i];
        if (cur_subtitle->timelines && cur_subtitle->fragment_timescale > 0) {
            ccur_subtitle->cur_seq_no = refreshed_seq_no(c, cur_subtitle, ccur_subtitle);

            if (ccur_subtitle->cur_seq_no >= 0) {
                move_timelines(ccur_subtitle, cur_subtitle, c);
            }
        }
        if (cur_subtitle->fragments) {
            move_segments(ccur_subtitle, cur_subtitle, c);
        }
        if (!cur_subtitle->timelines && !cur_subtitle->fragments)
            move_period(ccur_subtitle, cur_subtitle, c);
    }

    if (was_live && !c->is_live) {
        /* The presentation has ended. The last segment of a SegmentTemplate
         * with a duration was taken from the clock while it was live; it is
         * the end of mediaPresentationDuration now. SegmentTimeline and
         * SegmentList took theirs from the new manifest above. */
        struct representation **lists[] = { videos, audios, subtitles };
        int counts[] = { n_videos, n_audios, n_subtitles };
        av_log(s, AV_LOG_VERBOSE, "The live presentation has ended, the manifest is static\n");
        for (int l = 0; l < 3; l++)
            for (i = 0; i < counts[l]; i++)
                if (!lists[l][i]->n_timelines && !lists[l][i]->n_fragments)
                    lists[l][i]->last_seq_no = calc_max_seg_no(lists[l][i], c);
    }

finish:
    if (ret) {
        c->is_live = was_live;
        free_period_list(&c->period_list, &c->n_period_list);
        c->period_list = period_list;
        c->n_period_list = n_period_list;
    }
    // restore context
    if (c->base_url)
        av_free(base_url);
    else
        c->base_url  = base_url;
    if (ret)
        c->minimum_update_period = minimum_update_period;

    if (c->subtitles)
        free_subtitle_list(c);
    if (c->audios)
        free_audio_list(c);
    if (c->videos)
        free_video_list(c);

    c->n_subtitles = n_subtitles;
    c->subtitles = subtitles;
    c->n_audios = n_audios;
    c->audios = audios;
    c->n_videos = n_videos;
    c->videos = videos;
    if (!ret && c->multi_period)
        c->catalog_dirty = 1;
    return ret;
}

static struct fragment *get_current_fragment(struct representation *pls)
{
    int64_t min_seq_no = 0;
    int64_t max_seq_no = 0;
    struct fragment *seg = NULL;
    struct fragment *seg_ptr = NULL;
    DASHContext *c = pls->parent->priv_data;
    int reload_count = 0;
    int wait_count = 0;

try_again:
    while (( !ff_check_interrupt(c->interrupt_callback)&& pls->n_fragments > 0)) {
        if (pls->cur_seq_no >= 0 && pls->cur_seq_no < pls->n_fragments) {
            seg_ptr = pls->fragments[pls->cur_seq_no];
            seg = av_mallocz(sizeof(struct fragment));
            if (!seg) {
                return NULL;
            }
            seg->url = av_strdup(seg_ptr->url);
            if (!seg->url) {
                av_free(seg);
                return NULL;
            }
            seg->size = seg_ptr->size;
            seg->url_offset = seg_ptr->url_offset;
            seg->seekable = seg_ptr->seekable;
            return seg;
        } else if (c->multi_period && switch_to_next_part(pls) > 0) {
            /* the SegmentList of this Period has ended, the next Period is there */
            continue;
        } else if (c->is_live) {
            if (reload_count >= c->max_reload) {
                av_log(pls->parent, AV_LOG_ERROR,
                       "Reached max manifest reloads (%d) at seq %"PRId64"\n",
                       c->max_reload, pls->cur_seq_no);
                return NULL;
            }
            if (refresh_manifest(pls->parent) > 0) {
                /* manifest is still valid - wait instead of counting a reload */
                av_usleep(100*1000);
            } else {
                reload_count++;
            }
            if(c->is_startover)
            {
                pls->parent->duration = (int64_t) c->time_shift_buffer_depth * AV_TIME_BASE;
            }
        } else {
            break;
        }
    }
    if (!c->is_live && c->multi_period && !pls->n_fragments &&
        pls->cur_seq_no > pls->last_seq_no) {
        /* the last segment of this Period has been read */
        int ret = switch_to_next_part(pls);
        if (ret < 0)
            return NULL;
        if (ret > 0)
            goto try_again;
    }
    if (c->is_live) {
        /* several Periods: also a SegmentTemplate with a duration, to follow a new Period */
        if (pls->timelines || pls->fragments || c->n_periods > 1 || c->multi_period) {
            refresh_manifest(pls->parent);
            if(c->is_startover)
            {
                pls->parent->duration = (int64_t) c->time_shift_buffer_depth * AV_TIME_BASE;
            }
        }
        /* the bounds of the refreshed manifest */
        min_seq_no = calc_min_seg_no(pls->parent, pls);
        max_seq_no = calc_max_seg_no(pls, c);

        if (pls->cur_seq_no < min_seq_no) {
            av_log(pls->parent, AV_LOG_VERBOSE, "old fragment: cur[%"PRId64"] min[%"PRId64"] max[%"PRId64"]\n", (int64_t)pls->cur_seq_no, min_seq_no, max_seq_no);
            /* fell out of the time shift buffer, start again from the current edge */
            c->live_start_time = AV_NOPTS_VALUE;
            pls->cur_seq_no = c->multi_period ? multi_start_seq_no(pls->parent, pls) :
                                                calc_cur_seg_no(pls->parent, pls);
        } else if (pls->cur_seq_no > max_seq_no) {
            av_log(pls->parent, AV_LOG_VERBOSE, "new fragment: cur[%"PRId64"] min[%"PRId64"] max[%"PRId64"]\n", (int64_t)pls->cur_seq_no, min_seq_no, max_seq_no);

            /* this Period has ended and the next one is in the manifest */
            if (c->multi_period) {
                int ret = switch_to_next_part(pls);
                if (ret < 0)
                    return NULL;
                if (ret > 0)
                    goto try_again;
            }

            /* we are reading data too fast - wait and try again later, because we will get HTTP 404 ...*/
            if (++wait_count > c->max_reload) {
                av_log(pls->parent, AV_LOG_ERROR,
                       "Reached max manifest reloads (%d) at seq %"PRId64"\n",
                       c->max_reload, pls->cur_seq_no);
                return NULL;
            }
            av_usleep(100*1000);
            if (ff_check_interrupt(c->interrupt_callback))
                return NULL;
            goto try_again;
        } else {
            av_log(pls->parent, AV_LOG_VERBOSE, "cur fragment: cur[%"PRId64"] min[%"PRId64"] max[%"PRId64"]\n", (int64_t)pls->cur_seq_no, min_seq_no, max_seq_no);
        }
        seg = av_mallocz(sizeof(struct fragment));
        if (!seg) {
            return NULL;
        }
    } else if (pls->cur_seq_no <= pls->last_seq_no) {
        seg = av_mallocz(sizeof(struct fragment));
        if (!seg) {
            return NULL;
        }
    }
    if (seg) {
        char *tmpfilename;
        if (!pls->url_template) {
            av_log(pls->parent, AV_LOG_ERROR, "Cannot get fragment, missing template URL\n");
            av_free(seg);
            return NULL;
        }
        tmpfilename = av_mallocz(c->max_url_size);
        if (!tmpfilename) {
            av_free(seg);
            return NULL;
        }
        ff_dash_fill_tmpl_params(tmpfilename, c->max_url_size, pls->url_template, 0, pls->cur_seq_no, 0, get_segment_start_time_based_on_timeline(pls, pls->cur_seq_no));
        seg->url = av_strireplace(pls->url_template, pls->url_template, tmpfilename);
        if (!seg->url) {
            av_log(pls->parent, AV_LOG_WARNING, "Unable to resolve template url '%s', try to use origin template\n", pls->url_template);
            seg->url = av_strdup(pls->url_template);
            if (!seg->url) {
                av_log(pls->parent, AV_LOG_ERROR, "Cannot resolve template url '%s'\n", pls->url_template);
                av_free(tmpfilename);
                av_free(seg);
                return NULL;
            }
        }
        av_free(tmpfilename);
        seg->size = -1;
    }

    return seg;
}

static int read_from_url(struct representation *pls, struct fragment *seg,
                         uint8_t *buf, int buf_size)
{
    int ret;

    /* limit read if the fragment was only a part of a file */
    if (seg->size >= 0) {
        buf_size = FFMIN(buf_size, pls->cur_seg_size - pls->cur_seg_offset);
        if (buf_size <= 0)
            return AVERROR_EOF;
    }

    ret = avio_read(pls->input, buf, buf_size);
    if (ret > 0)
        pls->cur_seg_offset += ret;

    return ret;
}

/* 1 if part is one of the &-separated parameters of query or a run of them */
static int query_has_part(const char *query, const char *part)
{
    size_t len = strlen(part);

    for (const char *p = query; (p = strstr(p, part)); p++)
        if ((p == query || p[-1] == '&') && (p[len] == '\0' || p[len] == '&'))
            return 1;
    return 0;
}

/**
 * Add the query of the manifest url (inherit_manifest_query) and
 * url_add_query to the query of a segment url, before a fragment. A part
 * that the url has already (e.g. a BaseURL that carries the token) is not
 * added again.
 */
static int add_segment_query(DASHContext *c, char **url)
{
    char *parts[2] = { NULL, NULL };
    const char *fragment;
    AVBPrint bp;
    char *out;
    int ret = 0;

    if (c->inherit_manifest_query && c->base_url && strchr(c->base_url, '?')) {
        const char *query = strchr(c->base_url, '?') + 1;
        parts[0] = av_strndup(query, strcspn(query, "#"));
        if (!parts[0])
            return AVERROR(ENOMEM);
    }
    if (c->url_add_query) {
        parts[1] = av_strdup(c->url_add_query + strspn(c->url_add_query, "?&"));
        if (!parts[1]) {
            ret = AVERROR(ENOMEM);
            goto end;
        }
    }
    if ((!parts[0] || !*parts[0]) && (!parts[1] || !*parts[1]))
        goto end;

    fragment = strchr(*url, '#');
    av_bprint_init(&bp, 0, AV_BPRINT_SIZE_UNLIMITED);
    av_bprint_append_data(&bp, *url, fragment ? fragment - *url : strlen(*url));
    for (int i = 0; i < 2; i++) {
        const char *query, *sep;
        char last;
        if (!parts[i] || !*parts[i] || !av_bprint_is_complete(&bp))
            continue;
        query = strchr(bp.str, '?');
        if (query && query_has_part(query + 1, parts[i]))
            continue;
        last = bp.len ? bp.str[bp.len - 1] : '\0';
        sep  = !query ? "?" : (last == '?' || last == '&') ? "" : "&";
        av_bprintf(&bp, "%s%s", sep, parts[i]);
    }
    if (fragment)
        av_bprintf(&bp, "%s", fragment);
    if (!av_bprint_is_complete(&bp)) {
        av_bprint_finalize(&bp, NULL);
        ret = AVERROR(ENOMEM);
        goto end;
    }
    ret = av_bprint_finalize(&bp, &out);
    if (ret < 0)
        goto end;
    av_free(*url);
    *url = out;

end:
    av_free(parts[0]);
    av_free(parts[1]);
    return ret;
}

static int open_input(DASHContext *c, struct representation *pls, struct fragment *seg)
{
    AVDictionary *opts = NULL;
    char *url = NULL;
    int ret = 0;
    int is_http;

    url = av_mallocz(c->max_url_size);
    if (!url) {
        ret = AVERROR(ENOMEM);
        goto cleanup;
    }

    if (seg->size >= 0) {
        /* try to restrict the HTTP request to the part we want
         * (if this is in fact a HTTP request) */
        av_dict_set_int(&opts, "offset", seg->url_offset, 0);
        av_dict_set_int(&opts, "end_offset", seg->url_offset + seg->size, 0);
    }

    ff_make_absolute_url(url, c->max_url_size, c->base_url, seg->url);

    ret = add_segment_query(c, &url);
    if (ret < 0)
        goto cleanup;

    is_http = segment_is_http(url);
    if (!is_http)
    {
        /* the options below are http options. The file protocol has
         * a seekable option of its own, which only takes -1 and 0: with
         * seekable=1 a local file could not be opened at all. A local file
         * is opened with the defaults, as in FFmpeg without these patches;
         * the start of a byte range is looked up after opening. */
    }
    else if( pls->type == AVMEDIA_TYPE_SUBTITLE )
    {
        /* disable seeking for subtitles - subtitles are small and many servers doesn't support byterange for subtitles */
        av_dict_set(&opts, "seekable", "0", 0);
    }
    else if(seg->seekable || seg->size >= 0)
    {
        /* single big segment or byte range segment (several segments share
         * one file) - allow seeking and reconnect if needed, more robust when
         * the connection breaks in the middle of a range request */
        av_dict_set(&opts, "seekable", "1", 0);
        av_dict_set(&opts, "reconnect", "1", 0);
    }
    else
    {
        /* many smaller segments - disable seeking and allow keep-alive connection */
        av_dict_set(&opts, "seekable", "0", 0);
        av_dict_set(&opts, "multiple_requests", "1", 0);
    }

    av_log(pls->parent, AV_LOG_VERBOSE, "DASH request for url '%s', offset %"PRId64"\n",
           url, seg->url_offset);
    ret = open_url(pls->parent, &pls->input, url, &c->avio_opts, opts, NULL);

    if (ret >= 0 && !is_http && seg->size >= 0 && seg->url_offset > 0) {
        /* A byte range segment: http starts at the range with the offset
         * option, the file protocol does not know it and starts at the
         * beginning of the file. read_from_url() ends the segment after
         * seg->size bytes. */
        int64_t pos = avio_seek(pls->input, seg->url_offset, SEEK_SET);
        if (pos < 0) {
            ff_format_io_close(pls->parent, &pls->input);
            ret = pos;
        }
    }

cleanup:
    av_free(url);
    av_dict_free(&opts);
    pls->cur_seg_offset = 0;
    pls->cur_seg_size = seg->size;
    return ret;
}

static int update_init_section(struct representation *pls)
{
    static const int max_init_section_size = 1024 * 1024;
    DASHContext *c = pls->parent->priv_data;
    int64_t sec_size;
    int64_t urlsize;
    int ret;

    if (!pls->init_section || pls->init_sec_buf)
        return 0;

    ret = open_input(c, pls, pls->init_section);
    if (ret < 0) {
        av_log(pls->parent, AV_LOG_WARNING,
               "Failed to open an initialization section\n");
        return ret;
    }

    if (pls->init_section->size >= 0)
        sec_size = pls->init_section->size;
    else if ((urlsize = avio_size(pls->input)) >= 0)
        sec_size = urlsize;
    else
        sec_size = max_init_section_size;

    av_log(pls->parent, AV_LOG_DEBUG,
           "Downloading an initialization section of size %"PRId64"\n",
           sec_size);

    sec_size = FFMIN(sec_size, max_init_section_size);

    av_fast_malloc(&pls->init_sec_buf, &pls->init_sec_buf_size, sec_size);

    ret = read_from_url(pls, pls->init_section, pls->init_sec_buf,
                        pls->init_sec_buf_size);
    ff_format_io_close(pls->parent, &pls->input);

    if (ret < 0)
        return ret;

    pls->init_sec_data_len = ret;
    pls->init_sec_buf_read_offset = 0;

    return 0;
}

static int retryable_fragment_error(int error)
{
    return error == AVERROR_HTTP_NOT_FOUND || error == AVERROR_HTTP_SERVER_ERROR ||
           error == AVERROR(ETIMEDOUT) || error == AVERROR(ECONNRESET) ||
           error == AVERROR(ECONNREFUSED) || error == AVERROR(EPIPE) ||
           error == AVERROR(EIO) || error == AVERROR(EAGAIN);
}

/* Open the current media fragment. A live fragment that cannot be opened
 * for a reason that may pass (not published yet, a server or connection
 * error) is tried twice more, 400 ms apart, before the caller gives it up. */
static int open_media_fragment(DASHContext *c, struct representation *v)
{
    int ret, attempt;
    for (attempt = 0; ; attempt++) {
        if (ff_check_interrupt(c->interrupt_callback))
            return AVERROR_EXIT;
        ret = open_input(c, v, v->cur_seg);
        if (ret >= 0 || !c->is_live || attempt == 2 || !retryable_fragment_error(ret))
            return ret;
        av_log(v->parent, AV_LOG_WARNING,
               "Live fragment open failed (%s), retrying (%d/2)\n",
               av_err2str(ret), attempt + 1);
        /* Also works for DASH builds without network protocol support. */
        for (int waited = 0; waited < 400000; waited += 10000) {
            if (ff_check_interrupt(c->interrupt_callback))
                return AVERROR_EXIT;
            av_usleep(10000);
        }
    }
}

static int64_t seek_data(void *opaque, int64_t offset, int whence)
{
    struct representation *v = opaque;
    if (v->n_fragments && !v->init_sec_data_len) {
        return avio_seek(v->input, offset, whence);
    }

    return AVERROR(ENOSYS);
}

static int read_data(void *opaque, uint8_t *buf, int buf_size)
{
    int ret = 0;
    struct representation *v = opaque;
    DASHContext *c = v->parent->priv_data;

restart:
    if (!v->input || v->input_reuse) {
        v->input_reuse = 0;
        v->input_read_done = 0;
        free_fragment(&v->cur_seg);
        v->cur_seg = get_current_fragment(v);
        if (!v->cur_seg) {
            ret = ff_check_interrupt(c->interrupt_callback) ? AVERROR_EXIT : AVERROR_EOF;
            goto end;
        }

        /* load/update Media Initialization Section, if any */
        ret = update_init_section(v);
        if (ret)
            goto end;

        ret = open_media_fragment(c, v);
        if (ret < 0) {
            if (ff_check_interrupt(c->interrupt_callback)) {
                ret = AVERROR_EXIT;
                goto end;
            }
            av_log(v->parent, AV_LOG_WARNING, "Failed to open fragment of playlist\n");
            /* A live SegmentTemplate with a duration is read by the clock,
             * its manifest is not reloaded while segments come. A segment
             * that is not there may be one after the end: the manifest says
             * whether the presentation has ended (it is static then, and
             * the representation is read to its end). */
            if (c->is_live && !v->n_timelines && !v->n_fragments)
                refresh_manifest(v->parent);
            if (++v->n_open_failures > c->max_reload) {
                av_log(v->parent, AV_LOG_ERROR,
                       "Reached max consecutive fragment open failures (%d), giving up\n",
                       c->max_reload);
                ret = AVERROR_EOF;
                goto end;
            }
            v->cur_seq_no++;
            goto restart;
        }
        v->n_open_failures = 0;
    }

    if (v->init_sec_buf_read_offset < v->init_sec_data_len) {
        /* Push init section out first before first actual fragment */
        int copy_size = FFMIN(v->init_sec_data_len - v->init_sec_buf_read_offset, buf_size);
        memcpy(buf, v->init_sec_buf + v->init_sec_buf_read_offset, copy_size);
        v->init_sec_buf_read_offset += copy_size;
        ret = copy_size;
        goto end;
    }

    /* check the v->cur_seg, if it is null, get current and double check if the new v->cur_seg*/
    if (!v->cur_seg) {
        v->cur_seg = get_current_fragment(v);
    }
    if (!v->cur_seg) {
        ret = ff_check_interrupt(c->interrupt_callback) ? AVERROR_EXIT : AVERROR_EOF;
        goto end;
    }
    ret = read_from_url(v, v->cur_seg, buf, buf_size);
    if (ret > 0)
        goto end;

    /* A byte range segment read to its end gives a read of 0 bytes, which
     * returns 0. For the caller 0 is not an end: a demuxer that skips to
     * a position behind the data of the segment (a range that is shorter
     * than the media in it) asked for more forever. */
    if (!ret)
        ret = AVERROR_EOF;

    if (c->is_live || v->cur_seq_no < v->last_seq_no || next_part_rep(c, v)) {
        if (!v->is_restart_needed)
            v->cur_seq_no++;
        v->is_restart_needed = 1;
        /* segment completely received: keep the connection for the next one */
        if (c->http_persistent && v->input && avio_feof(v->input) && !v->input->error)
            v->input_read_done = 1;
    }

end:
    return ret;
}

static int nested_io_open(AVFormatContext *s, AVIOContext **pb, const char *url,
                          int flags, AVDictionary **opts)
{
    av_log(s, AV_LOG_ERROR,
           "A DASH playlist item '%s' referred to an external file '%s'. "
           "Opening this file was forbidden for security reasons\n",
           s->url, url);
    return AVERROR(EPERM);
}

static void close_demux_for_component(struct representation *pls)
{
    /* note: the internal buffer could have changed */
    av_freep(&pls->pb.pub.buffer);
    memset(&pls->pb, 0x00, sizeof(pls->pb));
    pls->ctx->pb = NULL;
    avformat_close_input(&pls->ctx);
}

static int reopen_demux_for_component(AVFormatContext *s, struct representation *pls,
                                      int continuing)
{
    DASHContext *c = s->priv_data;
    int64_t previous_period = pls->period_start;
    int reused_init = !!pls->init_sec_buf;
    const AVInputFormat *in_fmt = NULL;
    AVDictionary  *in_fmt_opts = NULL;
    uint8_t *avio_ctx_buffer  = NULL;
    int ret = 0, i;

    if (pls->ctx) {
        close_demux_for_component(pls);
    }

    if (ff_check_interrupt(&s->interrupt_callback)) {
        ret = AVERROR_EXIT;
        goto fail;
    }

    if (!(pls->ctx = avformat_alloc_context())) {
        ret = AVERROR(ENOMEM);
        goto fail;
    }

    avio_ctx_buffer  = av_malloc(INITIAL_BUFFER_SIZE);
    if (!avio_ctx_buffer ) {
        ret = AVERROR(ENOMEM);
        avformat_free_context(pls->ctx);
        pls->ctx = NULL;
        goto fail;
    }
    av_freep(&pls->pb.pub.buffer);
    ffio_init_context(&pls->pb, avio_ctx_buffer, INITIAL_BUFFER_SIZE, 0,
                      pls, read_data, NULL, c->is_live && !c->is_startover ? NULL : seek_data);

    /* a SegmentTemplate with a duration has neither timelines nor fragments,
     * but many segments: only a single file is seekable */
    if(pls->type == AVMEDIA_TYPE_SUBTITLE || pls->init_section || pls->n_timelines ||
       pls->n_fragments > 1 || pls->url_template || c->is_live)
    {
        pls->pb.pub.seekable = 0;
    }
    else
    {
        pls->pb.pub.seekable = AVIO_SEEKABLE_NORMAL;
    }

    if ((ret = ff_copy_whiteblacklists(pls->ctx, s)) < 0) {
        avformat_free_context(pls->ctx);
        pls->ctx = NULL;
        goto fail;
    }

    pls->ctx->flags = AVFMT_FLAG_CUSTOM_IO;
    pls->ctx->probesize = s->probesize > 0 ? s->probesize : 1024 * 4;
    pls->ctx->max_analyze_duration = s->max_analyze_duration > 0 ? s->max_analyze_duration : 4 * AV_TIME_BASE;
    pls->ctx->interrupt_callback = s->interrupt_callback;
    ret = av_probe_input_buffer(&pls->pb.pub, &in_fmt, "", NULL, 0, 0);
    if (ret < 0) {
        av_log(s, AV_LOG_ERROR, "Error when loading first fragment of playlist\n");
        avformat_free_context(pls->ctx);
        pls->ctx = NULL;
        goto fail;
    }

    pls->ctx->pb = &pls->pb.pub;
    pls->ctx->io_open  = nested_io_open;
    ffformatcontext(pls->ctx)->cenc_key_parent = s;

    if (c->cenc_decryption_key_url) {
        av_dict_set(&in_fmt_opts, "decryption_key_url", c->cenc_decryption_key_url, 0);
        if (pls->cenc_pssh)
            av_dict_set(&in_fmt_opts, "decryption_pssh", pls->cenc_pssh, 0);
        if (pls->cenc_kid)
            av_dict_set(&in_fmt_opts, "decryption_kid", pls->cenc_kid, 0);
    }

    if (pls->cenc_decryption_key)
        av_dict_set(&in_fmt_opts, "decryption_key", pls->cenc_decryption_key, 0);
    else if (c->cenc_decryption_key)
        av_dict_set(&in_fmt_opts, "decryption_key", c->cenc_decryption_key, 0);
    if (c->cenc_decryption_video_key)
        av_dict_set(&in_fmt_opts, "decryption_video_key", c->cenc_decryption_video_key, 0);
    if (c->cenc_decryption_audio_key)
        av_dict_set(&in_fmt_opts, "decryption_audio_key", c->cenc_decryption_audio_key, 0);

    if (pls->cenc_decryption_keys)
        av_dict_set(&in_fmt_opts, "decryption_keys", pls->cenc_decryption_keys, 0);
    else if (c->cenc_decryption_keys)
        av_dict_set(&in_fmt_opts, "decryption_keys", c->cenc_decryption_keys, 0);

    /* The fake last subtitle is a packet with the largest timestamp: the
     * end of the subtitles. A representation read in segments opens a
     * demuxer for every segment; with the packet at the end of each of them
     * the representation had the largest timestamp after its first segment
     * and was not read again (dash_read_packet() reads the representation
     * with the smallest one). Only the demuxer of the last segment gets it. */
    if(pls->type == AVMEDIA_TYPE_SUBTITLE && c->fake_last_subtitle &&
       (pls->n_fragments ? pls->cur_seq_no >= pls->n_fragments - 1 :
                           !c->is_live && pls->cur_seq_no >= pls->last_seq_no))
    {
        av_dict_set(&in_fmt_opts, "fake_last_subtitle", "1", 0);
    }

    // provide additional information from mpd if available
    ret = avformat_open_input(&pls->ctx, "", in_fmt, &in_fmt_opts); //pls->init_section->url
    av_dict_free(&in_fmt_opts);
    if (ret < 0)
        goto fail;
    /* Reopening the same AAC initialization section must not reapply its
     * encoder delay at every subsequent media segment. */
    if (continuing && reused_init && pls->init_section && previous_period == pls->period_start) {
        for (i = 0; i < pls->ctx->nb_streams; i++) {
            AVStream *st = pls->ctx->streams[i];
            if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO &&
                st->codecpar->codec_id == AV_CODEC_ID_AAC)
                ffstream(st)->skip_samples = 0;
        }
    }
    if (pls->n_fragments) {
#if FF_API_R_FRAME_RATE
        if (pls->framerate.den) {
            for (i = 0; i < pls->ctx->nb_streams; i++)
                pls->ctx->streams[i]->r_frame_rate = pls->framerate;
        }
#endif
        ret = avformat_find_stream_info(pls->ctx, NULL);
        if (ret < 0)
            goto fail;
    }

fail:
    return ret;
}

static int reliable_inner_rate(AVRational rate, AVRational time_base)
{
    return rate.num > 0 && rate.den > 0 &&
           (time_base.num <= 0 || time_base.den <= 0 ||
            av_cmp_q(rate, av_inv_q(time_base)));
}

static void sync_stream_frame_rate(const struct representation *pls, AVStream *st,
                                   const AVStream *ist, int initial, int period_changed)
{
    if (st->codecpar->codec_type != AVMEDIA_TYPE_VIDEO)
        return;
    if (pls->framerate.num > 0 && pls->framerate.den > 0) {
        st->avg_frame_rate = pls->framerate;
#if FF_API_R_FRAME_RATE
        st->r_frame_rate = pls->framerate;
#endif
    } else if (!initial && period_changed) {
        if (reliable_inner_rate(ist->avg_frame_rate, ist->time_base))
            st->avg_frame_rate = ist->avg_frame_rate;
#if FF_API_R_FRAME_RATE
        if (reliable_inner_rate(ist->r_frame_rate, ist->time_base))
            st->r_frame_rate = ist->r_frame_rate;
#endif
    }
}

static enum AVStreamParseType outer_parsing(const AVStream *inner)
{
    enum AVStreamParseType parsing = cffstream(inner)->need_parsing;

    /* av_read_frame() already parsed the nested stream into complete frames.
     * A second full AC-3 parser can retain the final frame across a Period. */
    if (inner->codecpar->codec_type == AVMEDIA_TYPE_AUDIO &&
        (inner->codecpar->codec_id == AV_CODEC_ID_AC3 ||
         inner->codecpar->codec_id == AV_CODEC_ID_EAC3) &&
        parsing == AVSTREAM_PARSE_FULL)
        return AVSTREAM_PARSE_HEADERS;
    return parsing;
}

static int open_demux_for_component(AVFormatContext *s, struct representation *pls)
{
    int ret = 0;
    int i;

    pls->parent = s;
    pls->cur_seq_no = ((DASHContext *)s->priv_data)->multi_period ?
                      multi_start_seq_no(s, pls) : calc_cur_seg_no(s, pls);

    if (!pls->last_seq_no)
        pls->last_seq_no = calc_max_seg_no(pls, s->priv_data);

    ret = reopen_demux_for_component(s, pls, 0);
    if (ret < 0)
        return ret;

    pls->assoc_stream = av_calloc(pls->ctx->nb_streams, sizeof(*pls->assoc_stream));
    pls->inner_codecpar = av_calloc(pls->ctx->nb_streams, sizeof(*pls->inner_codecpar));
    if (pls->ctx->nb_streams && (!pls->assoc_stream || !pls->inner_codecpar))
        return AVERROR(ENOMEM);
    pls->nb_assoc_stream = pls->ctx->nb_streams;

    for (i = 0; i < pls->ctx->nb_streams; i++) {
        AVStream *st = avformat_new_stream(s, NULL);
        FFStream *sti;
        const AVStream *ist = pls->ctx->streams[i];
        if (!st)
            return AVERROR(ENOMEM);

        sti = ffstream(st);
        pls->assoc_stream[i] = st;
        st->id = st->index;

        ret = avcodec_parameters_copy(st->codecpar, ist->codecpar);
        if (ret < 0)
            return ret;
        pls->inner_codecpar[i] = avcodec_parameters_alloc();
        if (!pls->inner_codecpar[i])
            return AVERROR(ENOMEM);
        ret = avcodec_parameters_copy(pls->inner_codecpar[i], ist->codecpar);
        if (ret < 0)
            return ret;
        ret = av_dict_set_int(&st->metadata, "dash_generation", 0, 0);
        if (ret < 0)
            return ret;
        ret = av_dict_set_int(&st->metadata, "dash_period_start", pls->period_start, 0);
        if (ret < 0)
            return ret;
        ret = av_dict_set(&st->metadata, "dash_available", "1", 0);
        if (ret < 0)
            return ret;

        avpriv_set_pts_info(st, ist->pts_wrap_bits, ist->time_base.num, ist->time_base.den);

        // copy disposition
        st->disposition = ist->disposition;
        if (pls->role) {
            st->disposition &= ~AV_DISPOSITION_DEFAULT;
            if (!av_strcasecmp(pls->role, "main"))
                st->disposition |= AV_DISPOSITION_DEFAULT;
        }
        sync_stream_frame_rate(pls, st, ist, 1, 0);
        sti->need_parsing = outer_parsing(ist);
    }

    for (i = 0; i < pls->ctx->nb_stream_groups; i++) {
        AVStreamGroup *istg = pls->ctx->stream_groups[i];
        AVStreamGroup *stg;

        if (istg->type != AV_STREAM_GROUP_PARAMS_LCEVC)
            continue;

        stg = avformat_stream_group_create(s, istg->type, NULL);
        if (!stg)
            return AVERROR(ENOMEM);

        stg->id = s->nb_stream_groups;

        for (int j = 0; j < istg->nb_entries; j++) {
            AVStream *ist = istg->entries[j]->stream;
            AVStream *st = pls->assoc_stream[ist->index];
            ret = avformat_stream_group_add_stream(stg, st);
            if (ret < 0)
                return ret;
        }

        switch (stg->type) {
        case AV_STREAM_GROUP_PARAMS_LCEVC: {
            AVStreamGroupLayeredVideo *ilcevc = istg->params.layered_video;
            AVStreamGroupLayeredVideo *lcevc = stg->params.layered_video;
            ret = av_opt_copy(lcevc, ilcevc);
            if (ret < 0)
                return ret;
            break;
        }
        default:
            av_unreachable("Unsupported Stream Group type should have been checked above");
        }

        // copy disposition
        stg->disposition = istg->disposition;
    }

    return 0;
}

static int is_common_init_section_exist(struct representation **pls, int n_pls)
{
    struct fragment *first_init_section = pls[0]->init_section;
    char *url =NULL;
    int64_t url_offset = -1;
    int64_t size = -1;
    int i = 0;

    if (first_init_section == NULL || n_pls == 0)
        return 0;

    url = first_init_section->url;
    url_offset = first_init_section->url_offset;
    size = pls[0]->init_section->size;
    for (i=0;i<n_pls;i++) {
        if (!pls[i]->init_section)
            continue;

        if (av_strcasecmp(pls[i]->init_section->url, url) ||
            pls[i]->init_section->url_offset != url_offset ||
            pls[i]->init_section->size != size) {
            return 0;
        }
    }
    return 1;
}

static int copy_init_section(struct representation *rep_dest, struct representation *rep_src)
{
    if (!rep_src->init_sec_buf) /* listed, not opened */
        return 0;
    rep_dest->init_sec_buf = av_mallocz(rep_src->init_sec_buf_size);
    if (!rep_dest->init_sec_buf) {
        av_log(rep_dest->ctx, AV_LOG_WARNING, "Cannot alloc memory for init_sec_buf\n");
        return AVERROR(ENOMEM);
    }
    memcpy(rep_dest->init_sec_buf, rep_src->init_sec_buf, rep_src->init_sec_data_len);
    rep_dest->init_sec_buf_size = rep_src->init_sec_buf_size;
    rep_dest->init_sec_data_len = rep_src->init_sec_data_len;
    rep_dest->cur_timestamp = rep_src->cur_timestamp;

    return 0;
}

static int copy_metadata(AVStream *st, const char *key, const char *value)
{
    if (value)
        return av_dict_set(&st->metadata, key, value, 0);
    return 0;
}

/* dash_subtitle_default_discard: the streams of all subtitle representations
 * start with AVDISCARD_ALL, so that the first read closes them and they do
 * not hold back audio and video; the caller enables the stream it wants. */
static void discard_initial_subtitles(DASHContext *c)
{
    int i, j;

    if (!c->subtitle_default_discard)
        return;
    for (i = 0; i < c->n_subtitles; i++)
        for (j = 0; j < c->subtitles[i]->nb_assoc_stream; j++)
            c->subtitles[i]->assoc_stream[j]->discard = AVDISCARD_ALL;
}

/* open_on_demand: is the manifest enough to list rep without opening it? */
static int can_list(DASHContext *c, const struct representation *rep)
{
    if (!c->open_on_demand || !rep->codecs || strchr(rep->codecs, ',') || rep->dependencyid)
        return 0;
    /* other mp4a object types are MP3, AC-3, ... */
    if (!av_strncasecmp(rep->codecs, "mp4a", 4) &&
        (av_strncasecmp(rep->codecs, "mp4a.40.", 8) || !strcmp(rep->codecs + 8, "34")))
        return 0;
    /* the mov demuxer has no codec for WebVTT in MP4 either */
    if (rep->type == AVMEDIA_TYPE_SUBTITLE && !av_strncasecmp(rep->codecs, "wvtt", 4))
        return 1;
    return manifest_codec_id(rep) != AV_CODEC_ID_NONE;
}

/* In place of open_demux_for_component(): the stream of rep is made from the
 * manifest and starts with AVDISCARD_ALL. The first read after the caller has
 * selected it opens rep, its first packet brings the real parameters. Until
 * then the stream has the metadata entry "dash_on_demand". */
static int list_component(AVFormatContext *s, struct representation *rep)
{
    AVStream *st;
    int ret;

    rep->parent = s;
    rep->cur_seq_no = ((DASHContext *)s->priv_data)->multi_period ?
                      multi_start_seq_no(s, rep) : calc_cur_seg_no(s, rep);
    if (!rep->last_seq_no)
        rep->last_seq_no = calc_max_seg_no(rep, s->priv_data);

    if ((ret = new_manifest_stream(s, rep)) < 0)
        return ret;
    st = rep->assoc_stream[0];
    if (!rep->role)
        st->disposition |= AV_DISPOSITION_DEFAULT;
    if (st->codecpar->codec_id == AV_CODEC_ID_AAC) {
        int object_type = atoi(rep->codecs + 8);
        if (object_type > 0)
            st->codecpar->profile = object_type - 1;
    }
    sync_stream_frame_rate(rep, st, st, 1, 0);
    rep->on_demand = rep->listed = 1;
    return av_dict_set(&st->metadata, "dash_on_demand", "1", 0);
}

static int open_or_list_component(AVFormatContext *s, struct representation *rep)
{
    if (can_list(s->priv_data, rep))
        return list_component(s, rep);
    return open_demux_for_component(s, rep);
}

static int dash_read_header(AVFormatContext *s)
{
    DASHContext *c = s->priv_data;
    struct representation *rep;
    AVProgram *program;
    int ret = 0;
    int stream_index = 0;
    int i, j;

    c->interrupt_callback = &s->interrupt_callback;
    c->cur_timestamp = AV_NOPTS_VALUE;
    c->live_start_time = AV_NOPTS_VALUE;
    c->first_pts_time = AV_NOPTS_VALUE;

    if ((ret = ffio_copy_url_options(s->pb, &c->avio_opts)) < 0)
        return ret;

    if ((ret = parse_manifest(s, s->url, s->pb)) < 0)
        return ret;

    if (c->multi_period) {
        /* the representations to read: those of the Period to start in */
        struct period *p = start_period(c);
        struct { struct representation ***reps; int *n; struct representation **src; int n_src; } lists[] = {
            { &c->videos,    &c->n_videos,    p ? p->videos    : NULL, p ? p->n_videos    : 0 },
            { &c->audios,    &c->n_audios,    p ? p->audios    : NULL, p ? p->n_audios    : 0 },
            { &c->subtitles, &c->n_subtitles, p ? p->subtitles : NULL, p ? p->n_subtitles : 0 },
        };
        if (!p) {
            av_log(s, AV_LOG_ERROR, "No period with representations\n");
            return AVERROR_INVALIDDATA;
        }
        av_log(s, AV_LOG_VERBOSE, "%d periods, starting in the one from %"PRId64" ms\n",
               c->n_period_list, p->start);
        for (i = 0; i < 3; i++) {
            for (j = 0; j < lists[i].n_src; j++) {
                rep = clone_rep(c, lists[i].src[j]);
                if (!rep)
                    return AVERROR(ENOMEM);
                ret = av_dynarray_add_nofree(lists[i].reps, lists[i].n, rep);
                if (ret < 0) {
                    free_representation(rep);
                    return ret;
                }
            }
        }
    }
    {
        struct representation **lists[] = { c->videos, c->audios, c->subtitles };
        int counts[] = { c->n_videos, c->n_audios, c->n_subtitles };
        for (i = 0; i < FF_ARRAY_ELEMS(lists); i++)
            for (j = 0; j < counts[i]; j++)
                lists[i][j]->track_rank = representation_rank(lists[i], counts[i], j);
    }
    for (i = 0; i < c->n_videos + c->n_audios + c->n_subtitles; i++) {
        rep = i < c->n_videos ? c->videos[i] :
              i < c->n_videos + c->n_audios ? c->audios[i - c->n_videos] :
              c->subtitles[i - c->n_videos - c->n_audios];
        /* the timestamps of the Period read first stay as they are */
        rep->part_offset = rep_part_offset(rep);
        rep->ts_base = rep->part_offset;
        rep->last_end = AV_NOPTS_VALUE;
        if ((rep->id && !rep->match_id && !(rep->match_id = av_strdup(rep->id))) ||
            (rep->lang && !rep->match_lang && !(rep->match_lang = av_strdup(rep->lang))) ||
            (rep->role && !rep->match_role && !(rep->match_role = av_strdup(rep->role))))
            return AVERROR(ENOMEM);
    }
    if (c->multi_period) {
        struct representation *first = c->n_videos ? c->videos[0] :
                                       c->n_audios ? c->audios[0] : c->subtitles[0];
        struct period *p = period_at(c, first->period_start);
        if (!p)
            return AVERROR_INVALIDDATA;
        map_period_tracks(p, NULL, AVMEDIA_TYPE_VIDEO, c->videos, c->n_videos);
        map_period_tracks(p, NULL, AVMEDIA_TYPE_AUDIO, c->audios, c->n_audios);
        map_period_tracks(p, NULL, AVMEDIA_TYPE_SUBTITLE, c->subtitles, c->n_subtitles);
    }

    /* If this isn't a live stream, fill the total duration of the
     * stream. */
    if (!c->is_live) {
        s->duration = (int64_t) c->media_presentation_duration * AV_TIME_BASE;
    }

    if(c->n_videos)
        c->is_init_section_common_video = is_common_init_section_exist(c->videos, c->n_videos);

    /* Open the demuxer for video and audio components if available */
    for (i = 0; i < c->n_videos; i++) {
        rep = c->videos[i];
        if (i > 0 && c->is_init_section_common_video) {
            ret = copy_init_section(rep, c->videos[0]);
            if (ret < 0)
                return ret;
        }
        rep->stream_index = stream_index;
        ret = open_or_list_component(s, rep);

        if (ret < 0)
            return ret;
        if (rep->nb_assoc_stream == 0)
            return AVERROR_PATCHWELCOME;
        stream_index += rep->nb_assoc_stream;
    }

    if(c->n_audios)
        c->is_init_section_common_audio = is_common_init_section_exist(c->audios, c->n_audios);

    for (i = 0; i < c->n_audios; i++) {
        rep = c->audios[i];
        if (i > 0 && c->is_init_section_common_audio) {
            ret = copy_init_section(rep, c->audios[0]);
            if (ret < 0)
                return ret;
        }
        rep->stream_index = stream_index;
        ret = open_or_list_component(s, rep);

        if (ret < 0)
            return ret;
        if (rep->nb_assoc_stream == 0)
            return AVERROR_PATCHWELCOME;
        stream_index += rep->nb_assoc_stream;
    }

    if (c->n_subtitles)
        c->is_init_section_common_subtitle = is_common_init_section_exist(c->subtitles, c->n_subtitles);

    for (i = 0; i < c->n_subtitles; i++) {
        rep = c->subtitles[i];
        if (i > 0 && c->is_init_section_common_subtitle) {
            ret = copy_init_section(rep, c->subtitles[0]);
            if (ret < 0)
                return ret;
        }
        rep->stream_index = stream_index;
        ret = open_or_list_component(s, rep);

        if (ret < 0)
            return ret;
        if (rep->nb_assoc_stream == 0)
            return AVERROR_PATCHWELCOME;
        stream_index += rep->nb_assoc_stream;
    }

    if (!stream_index)
        return AVERROR_INVALIDDATA;
    rep = c->n_videos ? c->videos[0] : c->n_audios ? c->audios[0] : c->subtitles[0];
    c->catalog_period_start = rep->period_start;
    if ((ret = av_dict_set_int(&s->metadata, "dash_period_start", c->catalog_period_start, 0)) < 0 ||
        (ret = av_dict_set_int(&s->metadata, "dash_catalog_generation", 0, 0)) < 0)
        return ret;

    /* Create a program */
    program = av_new_program(s, 0);
    if (!program)
        return AVERROR(ENOMEM);

    for (i = 0; i < c->n_videos; i++) {
        rep = c->videos[i];
        for (int j = 0; j < rep->nb_assoc_stream; j++)
            av_program_add_stream_index(s, 0, rep->assoc_stream[j]->index);
        if ((rep->bandwidth > 0 &&
             (ret = av_dict_set_int(&rep->assoc_stream[0]->metadata, "variant_bitrate", rep->bandwidth, 0)) < 0) ||
            (ret = copy_metadata(rep->assoc_stream[0], "id", rep->id)) < 0 ||
            (ret = copy_metadata(rep->assoc_stream[0], "language", rep->lang)) < 0 ||
            (ret = copy_metadata(rep->assoc_stream[0], "role", rep->role)) < 0)
            return ret;
    }
    for (i = 0; i < c->n_audios; i++) {
        rep = c->audios[i];
        for (int j = 0; j < rep->nb_assoc_stream; j++)
            av_program_add_stream_index(s, 0, rep->assoc_stream[j]->index);
        if ((rep->bandwidth > 0 &&
             (ret = av_dict_set_int(&rep->assoc_stream[0]->metadata, "variant_bitrate", rep->bandwidth, 0)) < 0) ||
            (ret = copy_metadata(rep->assoc_stream[0], "id", rep->id)) < 0 ||
            (ret = copy_metadata(rep->assoc_stream[0], "language", rep->lang)) < 0 ||
            (ret = copy_metadata(rep->assoc_stream[0], "role", rep->role)) < 0)
            return ret;
    }
    for (i = 0; i < c->n_subtitles; i++) {
        rep = c->subtitles[i];
        for (int j = 0; j < rep->nb_assoc_stream; j++)
            av_program_add_stream_index(s, 0, rep->assoc_stream[j]->index);
        if ((rep->bandwidth > 0 &&
             (ret = av_dict_set_int(&rep->assoc_stream[0]->metadata, "variant_bitrate", rep->bandwidth, 0)) < 0) ||
            (ret = copy_metadata(rep->assoc_stream[0], "id", rep->id)) < 0 ||
            (ret = copy_metadata(rep->assoc_stream[0], "language", rep->lang)) < 0 ||
            (ret = copy_metadata(rep->assoc_stream[0], "role", rep->role)) < 0)
            return ret;
    }

    /* Create stream groups if needed */
    for (i = 0; i < c->n_videos; i++) {
        struct representation *ref;
        rep = c->videos[i];
        if (!rep->dependencyid || !rep->codecs || !rep->nb_assoc_stream)
            continue;
        for (j = 0; j < c->n_videos; j++) {
            if (j == i)
                continue;
            ref = c->videos[j];
            if (!ref->nb_assoc_stream)
                continue;
            const AVDictionaryEntry *id = av_dict_get(ref->assoc_stream[0]->metadata, "id", NULL, AV_DICT_MATCH_CASE);
            if (id && !strcmp(rep->dependencyid, id->value))
                break;
        }
        if (j >= c->n_videos || !av_strstart(rep->codecs, "lvc1", NULL) ||
            rep->assoc_stream[0]->codecpar->codec_id != AV_CODEC_ID_LCEVC)
            continue;
        AVStreamGroup *stg = avformat_stream_group_create(s, AV_STREAM_GROUP_PARAMS_LCEVC, NULL);
        if (!stg)
            return AVERROR(ENOMEM);
        stg->params.layered_video->width  = rep->assoc_stream[0]->codecpar->width;
        stg->params.layered_video->height = rep->assoc_stream[0]->codecpar->height;
        ret = avformat_stream_group_add_stream(stg, ref->assoc_stream[0]);
        if (ret < 0)
            return ret;
        ret = avformat_stream_group_add_stream(stg, rep->assoc_stream[0]);
        if (ret < 0)
            return ret;
        stg->id = stg->index;
        stg->params.layered_video->el_index = stg->nb_entries - 1;
    }

    discard_initial_subtitles(c);
    return 0;
}

static int dash_seek(AVFormatContext *s, struct representation *pls,
                     int64_t seek_pos_msec, int flags, int dry_run);

/* The packets of a representation that was switched in are dropped up to
 * the playing position, but not if they are further away from it than this:
 * the representation was not placed there then (timestamps that do not
 * follow the manifest) and is read as it comes, as before. */
#define SWITCH_IN_DROP_MAX (30 * 90000)

/* Can a representation that is switched in during playback be placed at
 * the playing position by media time? The segment numbers of another
 * representation do not say where it is: every representation has its own
 * numbering, and a discarded one keeps its old number. */
static int switch_in_by_time(DASHContext *c, struct representation *pls)
{
    if (!pls->inactive || pls->type != AVMEDIA_TYPE_AUDIO ||
        c->cur_timestamp == AV_NOPTS_VALUE)
        return 0;
    if (pls->n_fragments == 1)
        return !c->is_live;
    return pls->fragment_timescale > 0 &&
           (pls->n_timelines > 0 || pls->fragment_duration > 0);
}

static void recheck_discard_flags(AVFormatContext *s, struct representation **p, int n)
{
    DASHContext *c = s->priv_data;
    int i, j, ret;

    for (i = 0; i < n; i++) {
        struct representation *pls = p[i];
        int needed = !pls->nb_assoc_stream;

        if (pls->unavailable)
            continue;
        for (int j = 0; j < pls->nb_assoc_stream; j++)
            needed |= pls->assoc_stream[j]->discard < AVDISCARD_ALL;

        if (!needed)
            pls->ended = 0;
        if (needed && !pls->ctx && !pls->ended) {
            int by_time = switch_in_by_time(c, pls);
            int64_t position = 0;

            pls->cur_seg_offset = 0;
            pls->init_sec_buf_read_offset = 0;
            /* A pending restart belongs to the closed demuxer. */
            pls->is_restart_needed = 0;
            pls->drop_pending = 0;
            if (by_time) {
                /* in ms, on the timeline of the returned packets */
                position = av_rescale(c->cur_timestamp, 1000, 90000);
            }
            if (by_time && pls->n_fragments != 1) {
                if (pls->n_timelines || c->multi_period) {
                    /* the segment of the SegmentTimeline (or of the
                     * Period), as for a seek */
                    ret = dash_seek(s, pls, position, 0, 1);
                    if (ret < 0 || pls->unavailable)
                        continue;
                } else {
                    /* Segments of a fixed duration are counted from the
                     * presentation time offset; the returned packets were
                     * shifted by first_pts_time. */
                    int64_t pos = position;

                    if (c->first_pts_time != AV_NOPTS_VALUE)
                        pos = av_sat_add64(pos, c->first_pts_time / 1000);
                    pos = av_sat_sub64(pos, av_rescale(pls->presentation_timeoffset,
                                                       1000, pls->fragment_timescale));
                    pls->cur_seq_no = pls->first_seq_no +
                                      av_rescale_rnd(FFMAX(pos, 0), pls->fragment_timescale,
                                                     pls->fragment_duration * 1000,
                                                     AV_ROUND_DOWN);
                    if (!c->is_live)
                        pls->cur_seq_no = FFMIN(pls->cur_seq_no,
                                                FFMAX(pls->last_seq_no, pls->first_seq_no));
                    pls->cur_timestamp = 0;
                }
                pls->drop_pending = 1;
                pls->drop_target  = c->cur_timestamp;
            } else if (!by_time && !(pls->on_demand && c->cur_timestamp == AV_NOPTS_VALUE)) {
                /* Catch up */
                for (j = 0; j < n; j++) {
                    pls->cur_seq_no = FFMAX(pls->cur_seq_no, p[j]->cur_seq_no);
                }
            }
            ret = reopen_demux_for_component(s, pls, 0);
            if (ret >= 0)
                pls->inactive = 0;
            else if (pls->on_demand && c->cur_timestamp == AV_NOPTS_VALUE)
                /* not again with every packet of the others: the caller sees
                 * that the stream still has "dash_on_demand" */
                pls->ended = 1;
            if (ret >= 0 && by_time && pls->n_fragments == 1) {
                /* single file: it was opened at its start, seek to the
                 * playing position (its packets are not shifted) */
                ret = AVERROR(EINVAL);
                if (c->multi_period) {
                    /* the Period of the position, then the position in its file */
                    ret = dash_seek(s, pls, position, AVSEEK_FLAG_BACKWARD, 0);
                } else if (position <= INT64_MAX / 1000 && position >= INT64_MIN / 1000) {
                    ff_read_frame_flush(pls->ctx);
                    ret = av_seek_frame(pls->ctx, -1, position * 1000, AVSEEK_FLAG_BACKWARD);
                }
                if (ret >= 0) {
                    pls->drop_pending = 1;
                    pls->drop_target  = c->cur_timestamp;
                } else {
                    av_log(s, AV_LOG_WARNING, "stream_index %d could not be placed at "
                           "%"PRId64" ms, it starts where it is: %s\n",
                           pls->stream_index, position, av_err2str(ret));
                }
            }
            av_log(s, AV_LOG_INFO, "Now receiving stream_index %d\n", pls->stream_index);
        } else if (!needed && pls->ctx) {
            close_demux_for_component(pls);
            ff_format_io_close(pls->parent, &pls->input);
            pls->inactive = 1;
            av_log(s, AV_LOG_INFO, "No longer receiving stream_index %d\n", pls->stream_index);
        }
    }
}

/* Does pkt (shifted already) lie before the position a representation was
 * switched in at? Ends with the first packet that does not, that has no
 * pts, or that shows that the representation was not placed there. */
static int switch_in_drop(struct representation *pls, const AVPacket *pkt, AVRational tb)
{
    int64_t ts;

    if (!pls->drop_pending)
        return 0;
    if (pkt->pts != AV_NOPTS_VALUE) {
        ts = av_rescale_q(pkt->pts, tb, (AVRational){1, 90000});
        if (ts < pls->drop_target && pls->drop_target - ts <= SWITCH_IN_DROP_MAX)
            return 1;
    }
    pls->drop_pending = 0;
    return 0;
}

static int codec_parameters_changed(const AVCodecParameters *a,
                                    const AVCodecParameters *b)
{
    if (a->codec_type != b->codec_type || a->codec_id != b->codec_id ||
        a->codec_tag != b->codec_tag || a->format != b->format ||
        a->profile != b->profile || a->level != b->level ||
        a->width != b->width || a->height != b->height ||
        a->sample_rate != b->sample_rate ||
        a->bits_per_coded_sample != b->bits_per_coded_sample ||
        a->bits_per_raw_sample != b->bits_per_raw_sample ||
        a->block_align != b->block_align || a->frame_size != b->frame_size ||
        a->field_order != b->field_order || a->color_range != b->color_range ||
        a->color_primaries != b->color_primaries || a->color_trc != b->color_trc ||
        a->color_space != b->color_space || a->chroma_location != b->chroma_location ||
        av_cmp_q(a->sample_aspect_ratio, b->sample_aspect_ratio) ||
        av_channel_layout_compare(&a->ch_layout, &b->ch_layout) ||
        a->extradata_size != b->extradata_size ||
        (a->extradata_size && memcmp(a->extradata, b->extradata, a->extradata_size)) ||
        a->nb_coded_side_data != b->nb_coded_side_data)
        return 1;
    for (int i = 0; i < a->nb_coded_side_data; i++) {
        const AVPacketSideData *x = &a->coded_side_data[i];
        const AVPacketSideData *y = &b->coded_side_data[i];
        if (x->type != y->type || x->size != y->size ||
            (x->size && memcmp(x->data, y->data, x->size)))
            return 1;
    }
    return 0;
}

static int metadata_differs(const AVDictionary *metadata, const char *key,
                            const char *value)
{
    const AVDictionaryEntry *entry = av_dict_get(metadata, key, NULL, 0);
    return value ? !entry || strcmp(entry->value, value) : !!entry;
}

/* Compare against the last inner configuration, not the outer codecpar:
 * probing and parsing may have enriched the latter since it was copied. */
static int update_stream_parameters(struct representation *pls, AVPacket *pkt)
{
    int i = pkt->stream_index, ret;
    AVStream *st = pls->assoc_stream[i];
    AVStream *ist = pls->ctx->streams[i];
    AVCodecParameters *old = pls->inner_codecpar[i];
    AVCodecParameters *copy = NULL, *snapshot = NULL;
    AVDictionary *metadata = NULL;
    const AVDictionaryEntry *generation;
    char start[32], bitrate[32];
    int config_changed, catalog_changed, period_changed, extra_changed, rate_changed = 0;

    snprintf(start, sizeof(start), "%"PRId64, pls->period_start);
    snprintf(bitrate, sizeof(bitrate), "%d", pls->bandwidth);
    config_changed = pls->on_demand || codec_parameters_changed(old, ist->codecpar);
    period_changed = metadata_differs(st->metadata, "dash_period_start", start);
    catalog_changed = !i &&
        (metadata_differs(st->metadata, "id", pls->id) ||
         metadata_differs(st->metadata, "language", pls->lang) ||
         metadata_differs(st->metadata, "role", pls->role) ||
         metadata_differs(st->metadata, "variant_bitrate",
                          pls->bandwidth > 0 ? bitrate : NULL));
    rate_changed = pls->framerate.num > 0 && pls->framerate.den > 0 &&
                   av_cmp_q(st->avg_frame_rate, pls->framerate);
#if FF_API_R_FRAME_RATE
    rate_changed |= pls->framerate.num > 0 && pls->framerate.den > 0 &&
                    av_cmp_q(st->r_frame_rate, pls->framerate);
#endif
    if (!config_changed && !period_changed && !catalog_changed && !rate_changed)
        return 0;
    extra_changed = old->extradata_size != ist->codecpar->extradata_size ||
                    (old->extradata_size &&
                     memcmp(old->extradata, ist->codecpar->extradata,
                            old->extradata_size));
    if (config_changed) {
        copy = avcodec_parameters_alloc();
        snapshot = avcodec_parameters_alloc();
        if (!copy || !snapshot) {
            ret = AVERROR(ENOMEM);
            goto end;
        }
        if ((ret = avcodec_parameters_copy(copy, ist->codecpar)) < 0 ||
            (ret = avcodec_parameters_copy(snapshot, ist->codecpar)) < 0)
            goto end;
        /* what the manifest said and the initialization section does not */
        if (pls->on_demand && copy->codec_id == st->codecpar->codec_id) {
            if (copy->profile == AV_PROFILE_UNKNOWN)
                copy->profile = st->codecpar->profile;
            if (copy->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC &&
                copy->ch_layout.nb_channels == st->codecpar->ch_layout.nb_channels &&
                (ret = av_channel_layout_copy(&copy->ch_layout, &st->codecpar->ch_layout)) < 0)
                goto end;
        }
    }
    if (config_changed && extra_changed &&
        !av_packet_side_data_get(pkt->side_data, pkt->side_data_elems,
                                 AV_PKT_DATA_NEW_EXTRADATA)) {
        uint8_t *data = av_packet_new_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA,
                                               copy->extradata_size);
        if (!data) {
            ret = AVERROR(ENOMEM);
            goto end;
        }
        if (copy->extradata_size)
            memcpy(data, copy->extradata, copy->extradata_size);
    }
    ret = av_dict_copy(&metadata, st->metadata, 0);
    if (ret < 0 ||
        (ret = av_dict_set(&metadata, "dash_period_start", start, 0)) < 0)
        goto end;
    if (catalog_changed &&
        ((ret = av_dict_set(&metadata, "id", pls->id, 0)) < 0 ||
         (ret = av_dict_set(&metadata, "language", pls->lang, 0)) < 0 ||
         (ret = av_dict_set(&metadata, "role", pls->role, 0)) < 0 ||
         (ret = av_dict_set(&metadata, "variant_bitrate",
                            pls->bandwidth > 0 ? bitrate : NULL, 0)) < 0))
        goto end;
    if ((ret = av_dict_set(&metadata, "dash_on_demand", NULL, 0)) < 0)
        goto end;
    generation = av_dict_get(st->metadata, "dash_generation", NULL, 0);
    if ((config_changed || catalog_changed || rate_changed) &&
        (ret = av_dict_set_int(&metadata, "dash_generation",
                               generation ? av_sat_add64(strtoll(generation->value, NULL, 10), 1) : 1, 0)) < 0)
        goto end;
    if (config_changed) {
        FFSWAP(AVCodecParameters, *st->codecpar, *copy);
        FFSWAP(AVCodecParameters, *old, *snapshot);
        ffstream(st)->need_context_update = 1;
        ffstream(st)->need_parsing = outer_parsing(ist);
    }
    sync_stream_frame_rate(pls, st, ist, 0, period_changed);
    if (catalog_changed || pls->on_demand) {
        st->disposition = ist->disposition;
        if (pls->role) {
            st->disposition &= ~AV_DISPOSITION_DEFAULT;
            if (!av_strcasecmp(pls->role, "main"))
                st->disposition |= AV_DISPOSITION_DEFAULT;
        }
    }
    pls->on_demand = 0;
    av_dict_free(&st->metadata);
    st->metadata = metadata;
    metadata = NULL;
    st->event_flags |= AVSTREAM_EVENT_FLAG_METADATA_UPDATED;
    pls->parent->event_flags |= AVFMT_EVENT_FLAG_METADATA_UPDATED;
    ret = 0;
end:
    av_dict_free(&metadata);
    avcodec_parameters_free(&copy);
    avcodec_parameters_free(&snapshot);
    return ret;
}

static int defer_stream_update(AVFormatContext *s, struct representation *pls,
                               const AVPacket *pkt)
{
    int i = pkt->stream_index;
    char start[32], bitrate[32];
    AVStream *st = pls->assoc_stream[i];
    const PacketListEntry *entry;

    /* find_stream_info may still hold packets with the old codecpar.  End
     * that probe and deliver its queue before publishing this packet's
     * configuration; dash_read_packet retains the packet in the meantime. */
    if (!ffformatcontext(s)->packet_buffer.head)
        return 0;
    snprintf(start, sizeof(start), "%"PRId64, pls->period_start);
    snprintf(bitrate, sizeof(bitrate), "%d", pls->bandwidth);
    if (((DASHContext *)s->priv_data)->multi_period &&
        ((DASHContext *)s->priv_data)->catalog_period_start != pls->period_start)
        return 1;
    if (!codec_parameters_changed(pls->inner_codecpar[i], pls->ctx->streams[i]->codecpar) &&
        !av_packet_side_data_get(pkt->side_data, pkt->side_data_elems,
                                 AV_PKT_DATA_NEW_EXTRADATA) &&
        !metadata_differs(st->metadata, "dash_period_start", start) &&
        (i || (!metadata_differs(st->metadata, "id", pls->id) &&
               !metadata_differs(st->metadata, "language", pls->lang) &&
               !metadata_differs(st->metadata, "role", pls->role) &&
               !metadata_differs(st->metadata, "variant_bitrate",
                                 pls->bandwidth > 0 ? bitrate : NULL))))
        return 0;
    for (entry = ffformatcontext(s)->packet_buffer.head; entry; entry = entry->next)
        if (entry->pkt.stream_index == st->index)
            return 1;
    return 0;
}

static enum AVCodecID manifest_codec_id(const struct representation *rep)
{
    unsigned tag;
    if (!rep->codecs || strlen(rep->codecs) < 4)
        return AV_CODEC_ID_NONE;
    if (!av_strncasecmp(rep->codecs, "mp4a", 4))
        return AV_CODEC_ID_AAC;
    if (rep->type == AVMEDIA_TYPE_SUBTITLE)
        return !av_strncasecmp(rep->codecs, "stpp", 4) ? AV_CODEC_ID_TTML : AV_CODEC_ID_NONE;
    tag = MKTAG(rep->codecs[0], rep->codecs[1], rep->codecs[2], rep->codecs[3]);
    return ff_codec_get_id(rep->type == AVMEDIA_TYPE_AUDIO ?
                           ff_codec_movaudio_tags : ff_codec_movvideo_tags, tag);
}

static int add_catalog_rep(AVFormatContext *s, const struct representation *src, int rank)
{
    DASHContext *c = s->priv_data;
    struct representation *rep = clone_rep(c, src);
    struct representation ***list;
    int *count, ret;

    if (!rep)
        return AVERROR(ENOMEM);
    switch (src->type) {
    case AVMEDIA_TYPE_VIDEO: list = &c->videos; count = &c->n_videos; break;
    case AVMEDIA_TYPE_AUDIO: list = &c->audios; count = &c->n_audios; break;
    case AVMEDIA_TYPE_SUBTITLE: list = &c->subtitles; count = &c->n_subtitles; break;
    default: free_representation(rep); return AVERROR_INVALIDDATA;
    }
    rep->track_rank = rank;
    rep->ts_base = c->n_videos ? c->videos[0]->ts_base :
                   c->n_audios ? c->audios[0]->ts_base :
                   c->n_subtitles ? c->subtitles[0]->ts_base : rep->part_offset;
    rep->last_end = AV_NOPTS_VALUE;
    rep->cur_timestamp = c->cur_timestamp == AV_NOPTS_VALUE ? 0 : c->cur_timestamp;
    if ((ret = new_manifest_stream(s, rep)) < 0)
        goto fail;
    if ((ret = av_dynarray_add_nofree(list, count, rep)) < 0)
        goto fail;
    av_program_add_stream_index(s, 0, rep->stream_index);
    rep->assoc_stream[0]->event_flags |= AVSTREAM_EVENT_FLAG_METADATA_UPDATED;
    return 0;
fail:
    free_representation(rep);
    return ret;
}

/* A stream with what the manifest says about rep, which is not opened: it is
 * discarded until the caller selects it. */
static int new_manifest_stream(AVFormatContext *s, struct representation *rep)
{
    AVStream *st;
    int ret;

    rep->inactive = 1;
    rep->assoc_stream = av_calloc(1, sizeof(*rep->assoc_stream));
    rep->inner_codecpar = av_calloc(1, sizeof(*rep->inner_codecpar));
    if (!rep->assoc_stream || !rep->inner_codecpar)
        return AVERROR(ENOMEM);
    rep->nb_assoc_stream = 1;
    rep->inner_codecpar[0] = avcodec_parameters_alloc();
    if (!rep->inner_codecpar[0] || !(st = avformat_new_stream(s, NULL)))
        return AVERROR(ENOMEM);
    rep->assoc_stream[0] = st;
    rep->stream_index = st->index;
    st->id = st->index;
    st->discard = AVDISCARD_ALL;
    avpriv_set_pts_info(st, 64, 1, 90000);
    st->codecpar->codec_type = rep->type;
    st->codecpar->codec_id = manifest_codec_id(rep);
    st->codecpar->width = rep->width;
    st->codecpar->height = rep->height;
    st->codecpar->sample_rate = rep->sample_rate;
    if (rep->channels)
        av_channel_layout_default(&st->codecpar->ch_layout, rep->channels);
    if (rep->role && !av_strcasecmp(rep->role, "main"))
        st->disposition |= AV_DISPOSITION_DEFAULT;
    if ((ret = avcodec_parameters_copy(rep->inner_codecpar[0], st->codecpar)) < 0 ||
        (ret = av_dict_set(&st->metadata, "id", rep->id, 0)) < 0 ||
        (ret = av_dict_set(&st->metadata, "language", rep->lang, 0)) < 0 ||
        (ret = av_dict_set(&st->metadata, "role", rep->role, 0)) < 0 ||
        (ret = av_dict_set_int(&st->metadata, "dash_generation", 0, 0)) < 0 ||
        (ret = av_dict_set_int(&st->metadata, "dash_period_start", rep->period_start, 0)) < 0 ||
        (ret = av_dict_set(&st->metadata, "dash_available", "1", 0)) < 0)
        return ret;
    if (rep->bandwidth > 0 &&
        (ret = av_dict_set_int(&st->metadata, "variant_bitrate", rep->bandwidth, 0)) < 0)
        return ret;
    return 0;
}

static int update_manifest_codec(struct representation *rep, const struct representation *src)
{
    AVStream *st = rep->assoc_stream[0];
    AVCodecParameters *par;
    enum AVCodecID id = manifest_codec_id(src);
    int ret;

    if (rep->ctx || id == AV_CODEC_ID_NONE ||
        (id == st->codecpar->codec_id &&
         (!src->width || src->width == st->codecpar->width) &&
         (!src->height || src->height == st->codecpar->height) &&
         (!src->sample_rate || src->sample_rate == st->codecpar->sample_rate) &&
         (!src->channels || src->channels == st->codecpar->ch_layout.nb_channels)))
        return 0;
    par = avcodec_parameters_alloc();
    if (!par)
        return AVERROR(ENOMEM);
    if (id == st->codecpar->codec_id) {
        ret = avcodec_parameters_copy(par, st->codecpar);
        if (ret < 0) {
            avcodec_parameters_free(&par);
            return ret;
        }
    }
    par->codec_type = src->type;
    par->codec_id = id;
    if (src->width)
        par->width = src->width;
    if (src->height)
        par->height = src->height;
    if (src->sample_rate)
        par->sample_rate = src->sample_rate;
    if (src->channels) {
        av_channel_layout_uninit(&par->ch_layout);
        av_channel_layout_default(&par->ch_layout, src->channels);
    }
    FFSWAP(AVCodecParameters, *st->codecpar, *par);
    avcodec_parameters_free(&par);
    ffstream(st)->need_context_update = 1;
    return 1;
}

static int refresh_rep_info(struct representation *rep, const struct representation *src)
{
    char *id = NULL, *lang = NULL, *role = NULL, *codecs = NULL;
    if ((src->id && !(id = av_strdup(src->id))) ||
        (src->lang && !(lang = av_strdup(src->lang))) ||
        (src->role && !(role = av_strdup(src->role))) ||
        (src->codecs && !(codecs = av_strdup(src->codecs)))) {
        av_free(id); av_free(lang); av_free(role); av_free(codecs);
        return AVERROR(ENOMEM);
    }
    av_freep(&rep->id);
    av_freep(&rep->lang);
    av_freep(&rep->role);
    av_freep(&rep->codecs);
    rep->id = id;
    rep->lang = lang;
    rep->role = role;
    rep->codecs = codecs;
    rep->bandwidth = src->bandwidth;
    rep->framerate = src->framerate;
    rep->width = src->width;
    rep->height = src->height;
    rep->sample_rate = src->sample_rate;
    rep->channels = src->channels;
    return 0;
}

static int publish_catalog_stream(AVFormatContext *s, struct representation *rep,
                                  const struct representation *src, int64_t start,
                                  int codec_changed)
{
    int changed = 0, ret;
    char start_value[32], bitrate[32];

    snprintf(start_value, sizeof(start_value), "%"PRId64, start);
    if (src)
        snprintf(bitrate, sizeof(bitrate), "%d", src->bandwidth);
    for (int i = 0; i < rep->nb_assoc_stream; i++) {
        AVStream *st = rep->assoc_stream[i];
        const AVDictionaryEntry *generation;
        int config_changed = (!i && codec_changed) ||
                             metadata_differs(st->metadata, "dash_available", src ? "1" : "0");
        int period_changed = metadata_differs(st->metadata, "dash_period_start", start_value);
        const AVDictionaryEntry *available = av_dict_get(st->metadata, "dash_available", NULL, 0);
        /* A dormant parser can still hold the last frame of an older Period. */
        if (src && available && !strcmp(available->value, "0") && ffstream(st)->parser) {
            av_parser_close(ffstream(st)->parser);
            ffstream(st)->parser = NULL;
        }
        if (src && !i) {
            config_changed |= metadata_differs(st->metadata, "id", src->id) ||
                              metadata_differs(st->metadata, "language", src->lang) ||
                              metadata_differs(st->metadata, "role", src->role) ||
                              metadata_differs(st->metadata, "variant_bitrate",
                                               src->bandwidth > 0 ? bitrate : NULL);
        }
        if (!config_changed && !period_changed)
            continue;
        generation = av_dict_get(st->metadata, "dash_generation", NULL, 0);
        if (config_changed) {
            int64_t value = generation ? strtoll(generation->value, NULL, 10) : 0;
            if ((ret = av_dict_set_int(&st->metadata, "dash_generation", av_sat_add64(value, 1), 0)) < 0)
                return ret;
        }
        if ((ret = av_dict_set(&st->metadata, "dash_available", src ? "1" : "0", 0)) < 0 ||
            (ret = av_dict_set(&st->metadata, "dash_period_start", start_value, 0)) < 0)
            return ret;
        if (src && !i) {
            if ((ret = av_dict_set(&st->metadata, "id", src->id, 0)) < 0 ||
                (ret = av_dict_set(&st->metadata, "language", src->lang, 0)) < 0 ||
                (ret = av_dict_set(&st->metadata, "role", src->role, 0)) < 0 ||
                (ret = av_dict_set(&st->metadata, "variant_bitrate",
                                   src->bandwidth > 0 ? bitrate : NULL, 0)) < 0)
                return ret;
            st->disposition &= ~AV_DISPOSITION_DEFAULT;
            if (src->role && !av_strcasecmp(src->role, "main"))
                st->disposition |= AV_DISPOSITION_DEFAULT;
        }
        st->event_flags |= AVSTREAM_EVENT_FLAG_METADATA_UPDATED;
        changed |= config_changed || period_changed;
    }
    return changed;
}

/* The catalog follows a packet's Period, never a future MPD announcement. */
static int reconcile_catalog(AVFormatContext *s, struct period *p,
                             struct representation *current)
{
    DASHContext *c = s->priv_data;
    struct representation **sources[] = { p->videos, p->audios, p->subtitles };
    int source_counts[] = { p->n_videos, p->n_audios, p->n_subtitles };
    int changed = p->start != c->catalog_period_start, ret;

    map_period_tracks(p, NULL, AVMEDIA_TYPE_VIDEO, c->videos, c->n_videos);
    map_period_tracks(p, NULL, AVMEDIA_TYPE_AUDIO, c->audios, c->n_audios);
    map_period_tracks(p, NULL, AVMEDIA_TYPE_SUBTITLE, c->subtitles, c->n_subtitles);
    for (int l = 0; l < 3; l++) {
        for (int i = 0; i < source_counts[l]; i++) {
            struct representation *src = sources[l][i];
            struct representation **list = l == 0 ? c->videos : l == 1 ? c->audios : c->subtitles;
            int n = l == 0 ? c->n_videos : l == 1 ? c->n_audios : c->n_subtitles;
            int rank = src->track_rank, found = 0;
            for (int j = 0; j < n; j++)
                if (list[j]->track_rank == rank && matches_track(list[j], src)) {
                    found = 1;
                    break;
                }
            if (!found) {
                if ((ret = add_catalog_rep(s, src, rank)) < 0)
                    return ret;
                changed = 1;
            }
        }
    }
    for (int l = 0; l < 3; l++) {
        struct representation **list = l == 0 ? c->videos : l == 1 ? c->audios : c->subtitles;
        int n = l == 0 ? c->n_videos : l == 1 ? c->n_audios : c->n_subtitles;
        for (int i = 0; i < n; i++) {
            struct representation *rep = list[i];
            struct representation *src = match_rep(p, rep, list, n);
            int codec_changed = 0;
            if (rep != current && (!src || (rep->period_start != p->start &&
                                            rep->period_start < p->start))) {
                if (rep->ctx)
                    close_demux_for_component(rep);
                ff_format_io_close(s, &rep->input);
                rep->inactive = 1;
                rep->ended = !src;
                rep->unavailable = !src;
                if (src) {
                    if ((ret = load_part(c, rep, src)) < 0)
                        return ret;
                    rep->cur_seq_no = part_seq_at(rep, p->start);
                    rep->cur_timestamp = c->cur_timestamp == AV_NOPTS_VALUE ? 0 : c->cur_timestamp;
                }
            } else if (src && rep->unavailable) {
                rep->unavailable = 0;
                rep->ended = 0;
            }
            if (src && rep->period_start == p->start) {
                if ((ret = refresh_rep_info(rep, src)) < 0)
                    return ret;
                if (rep != current && (codec_changed = update_manifest_codec(rep, src)) < 0)
                    return codec_changed;
            }
            ret = publish_catalog_stream(s, rep, src, p->start, codec_changed);
            if (ret < 0)
                return ret;
            changed |= ret;
        }
    }
    if (changed) {
        c->catalog_period_start = p->start;
        c->catalog_generation = av_sat_add64(c->catalog_generation, 1);
        if ((ret = av_dict_set_int(&s->metadata, "dash_period_start", p->start, 0)) < 0 ||
            (ret = av_dict_set_int(&s->metadata, "dash_catalog_generation",
                                   c->catalog_generation, 0)) < 0)
            return ret;
        s->event_flags |= AVFMT_EVENT_FLAG_METADATA_UPDATED;
    }
    c->catalog_dirty = 0;
    return 0;
}

static int advance_empty_period(AVFormatContext *s)
{
    DASHContext *c = s->priv_data;
    struct representation **lists[] = { c->videos, c->audios, c->subtitles };
    int counts[] = { c->n_videos, c->n_audios, c->n_subtitles };
    struct period *next = NULL;
    struct representation *reference = NULL;
    int selected_ended = 0, ret;

    if (!c->multi_period)
        return AVERROR_EOF;
    for (int l = 0; l < 3; l++)
        for (int i = 0; i < counts[l]; i++)
            if (lists[l][i]->ended && !lists[l][i]->unavailable)
                for (int j = 0; j < lists[l][i]->nb_assoc_stream; j++)
                    if (lists[l][i]->assoc_stream[j]->discard < AVDISCARD_ALL) {
                        selected_ended = 1;
                        if (!reference)
                            reference = lists[l][i];
                    }
    if (!selected_ended)
        return AVERROR_EOF;
    for (int i = 0; i < c->n_period_list; i++) {
        struct period *p = c->period_list[i];
        if (p->start > c->catalog_period_start && (!next || p->start < next->start))
            next = p;
    }
    if (!next)
        return AVERROR_EOF;
    if (ffformatcontext(s)->packet_buffer.head)
        return AVERROR_EOF;
    if (c->is_live &&
        av_gettime() / 1000 - c->availability_start_time * 1000 < next->start + 4000)
        return AVERROR(EAGAIN);
    if (reference) {
        int64_t shift = reference->ts_base;
        if (reference->n_fragments != 1 && c->first_pts_time != AV_NOPTS_VALUE)
            shift = av_sat_add64(shift, c->first_pts_time);
        c->cur_timestamp = av_rescale(av_sat_sub64(av_rescale(next->start, 1000, 1),
                                                  shift), 90000, AV_TIME_BASE);
    }
    ret = reconcile_catalog(s, next, NULL);
    return ret < 0 ? ret : AVERROR(EAGAIN);
}

/* Allowed distance of the first packet of a Period from that Period before
 * its timestamps are taken as they come (AV_TIME_BASE) */
#define PART_CHECK_SLACK (60 * AV_TIME_BASE)

/*
 * A packet of a manifest with several Periods: into the time base of its
 * stream, shifted from the media time of its Period to the presentation
 * time (relative to the Period read first). The first packet of a Period
 * shows whether its media time matches presentationTimeOffset; if not, the
 * Period is joined to the end of the last packet. Audio packets outside
 * their Period are dropped (1): the segments at the ends of a Period may
 * reach into the next one, the frames do not end on the Period boundary.
 */
static int multi_period_packet(AVFormatContext *s, struct representation *pls, AVPacket *pkt)
{
    DASHContext *c = s->priv_data;
    AVRational itb, tb;
    int64_t pts, start, end;

    if (pkt->stream_index >= pls->nb_assoc_stream || pkt->stream_index >= pls->ctx->nb_streams)
        return 1; /* a stream this representation did not have in its first Period */
    itb = pls->ctx->streams[pkt->stream_index]->time_base;
    tb  = pls->assoc_stream[pkt->stream_index]->time_base;
    if (av_cmp_q(itb, tb))
        av_packet_rescale_ts(pkt, itb, tb);
    if (pkt->pts == AV_NOPTS_VALUE && pkt->dts == AV_NOPTS_VALUE)
        return 0;
    pts = av_rescale_q(pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts, tb, AV_TIME_BASE_Q);

    start = av_sat_sub64(pls->period_start * 1000, pls->ts_base);
    /* a length of 0 is not an end: a reloaded live manifest can give the
     * Period being read and the one after it the same start for a while */
    end = pls->period_duration > 0 ?
          av_sat_sub64((pls->period_start + pls->period_duration) * 1000, pls->ts_base) : INT64_MAX;
    if (!pls->part_checked) {
        int64_t shifted, upper = end;

        pls->part_checked = 1;
        pls->part_trusted = 1;
        pls->part_shift   = pls->part_offset - pls->ts_base;
        shifted = av_sat_add64(pts, pls->part_shift);
        if (upper == INT64_MAX && c->is_live)
            upper = (av_gettime() / 1000 - c->availability_start_time * 1000) * 1000 - pls->ts_base;
        if (shifted < start - PART_CHECK_SLACK || (upper != INT64_MAX && shifted > upper + PART_CHECK_SLACK)) {
            pls->part_trusted = 0;
            pls->part_shift = pls->last_end != AV_NOPTS_VALUE ? pls->last_end - pts : 0;
            av_log(s, AV_LOG_WARNING, "stream_index %d: the media time of the period from %"PRId64" ms "
                   "does not match its presentationTimeOffset, the period follows the last packet\n",
                   pls->stream_index, pls->period_start);
        }
    }
    if (pls->part_shift) {
        int64_t off = av_rescale_q(pls->part_shift, AV_TIME_BASE_Q, tb);
        if (pkt->pts != AV_NOPTS_VALUE)
            pkt->pts += off;
        if (pkt->dts != AV_NOPTS_VALUE)
            pkt->dts += off;
        pts = av_sat_add64(pts, pls->part_shift);
    }
    if (pls->part_trusted && pls->type == AVMEDIA_TYPE_AUDIO &&
        (av_sat_add64(pts, av_rescale_q(FFMAX(pkt->duration, 0), tb, AV_TIME_BASE_Q)) <= start ||
         pts >= end))
        return 1;
    pls->last_end = av_sat_add64(pts, av_rescale_q(FFMAX(pkt->duration, 0), tb, AV_TIME_BASE_Q));
    return 0;
}

static int dash_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    DASHContext *c = s->priv_data;
    int ret = 0, i;
    int64_t mints = 0;
    struct representation *cur = NULL;
    struct representation *rep = NULL;

    if (c->pending_rep) {
        AVRational tb = c->pending_time_base;
        if (ffformatcontext(s)->packet_buffer.head)
            return AVERROR_EOF;
        cur = c->pending_rep;
        c->pending_rep = NULL;
        if (cur->assoc_stream[c->pending_packet->stream_index]->discard >= AVDISCARD_ALL) {
            av_packet_unref(c->pending_packet);
            cur = NULL;
        } else {
            av_packet_move_ref(pkt, c->pending_packet);
            ret = update_stream_parameters(cur, pkt);
            if (ret < 0) {
                av_packet_unref(pkt);
                return ret;
            }
            if (c->multi_period &&
                (c->catalog_period_start != cur->period_start || c->catalog_dirty)) {
                struct period *p = period_at(c, cur->period_start);
                if (p && (ret = reconcile_catalog(s, p, cur)) < 0) {
                    av_packet_unref(pkt);
                    return ret;
                }
            }
            cur->cur_timestamp = av_rescale(pkt->pts, (int64_t)tb.num * 90000, tb.den);
            if (pkt->pts != AV_NOPTS_VALUE && cur->type != AVMEDIA_TYPE_SUBTITLE)
                c->cur_timestamp = cur->cur_timestamp;
            pkt->stream_index = cur->assoc_stream[pkt->stream_index]->index;
            return 0;
        }
    }

    if (c->catalog_dirty && !ffformatcontext(s)->packet_buffer.head) {
        struct period *p = period_at(c, c->catalog_period_start);
        if (p && (ret = reconcile_catalog(s, p, NULL)) < 0)
            return ret;
    }
    recheck_discard_flags(s, c->videos, c->n_videos);
    recheck_discard_flags(s, c->audios, c->n_audios);
    recheck_discard_flags(s, c->subtitles, c->n_subtitles);

    for (i = 0; i < c->n_videos; i++) {
        rep = c->videos[i];
        if (!rep->ctx)
            continue;
        if (!cur || rep->cur_timestamp < mints) {
            cur = rep;
            mints = rep->cur_timestamp;
        }
    }
    for (i = 0; i < c->n_audios; i++) {
        rep = c->audios[i];
        if (!rep->ctx)
            continue;
        if (!cur || rep->cur_timestamp < mints) {
            cur = rep;
            mints = rep->cur_timestamp;
        }
    }

    for (i = 0; i < c->n_subtitles; i++) {
        rep = c->subtitles[i];
        if (!rep->ctx)
            continue;
        if (!cur || rep->cur_timestamp < mints) {
            cur = rep;
            mints = rep->cur_timestamp;
        }
    }

    if (!cur) {
        return advance_empty_period(s);
    }
    while (!ff_check_interrupt(c->interrupt_callback) && !ret) {
        ret = av_read_frame(cur->ctx, pkt);
        if (ret >= 0) {
            AVRational tb = cur->ctx->streams[0]->time_base;

            if (pkt->stream_index < 0 || pkt->stream_index >= cur->nb_assoc_stream ||
                pkt->stream_index >= cur->ctx->nb_streams) {
                av_packet_unref(pkt);
                continue;
            }
            if (c->multi_period) {
                if (multi_period_packet(s, cur, pkt)) {
                    av_packet_unref(pkt);
                    if (ff_check_interrupt(c->interrupt_callback))
                        return AVERROR_EXIT;
                    continue;
                }
                tb = cur->assoc_stream[pkt->stream_index]->time_base;
            } else if (cur->listed) {
                tb = cur->assoc_stream[pkt->stream_index]->time_base;
                av_packet_rescale_ts(pkt, cur->ctx->streams[pkt->stream_index]->time_base, tb);
            }
            if(cur->n_fragments != 1)
            {
                /* in multifragments mode - ensure, that PTS always starts from 0.
                 * All representations subtract the same media time - the time of
                 * the first packet of the session - so that the offset between
                 * audio and video is kept instead of being cut away. */
                if (cur->first_pts == INT64_MIN && pkt->pts != AV_NOPTS_VALUE)
                {
                    if (c->first_pts_time == AV_NOPTS_VALUE)
                        c->first_pts_time = av_rescale_q(pkt->pts, tb, AV_TIME_BASE_Q);
                    cur->first_pts = av_rescale_q(c->first_pts_time, AV_TIME_BASE_Q, tb);
                    av_log(c, AV_LOG_TRACE, "Setting first PTS to pos[%" PRId64 "] for %s\n", cur->first_pts, cur->id);
                }

                if (cur->first_pts != INT64_MIN)
                {
                    if (pkt->pts != AV_NOPTS_VALUE)
                        pkt->pts -= cur->first_pts;
                    if (pkt->dts != AV_NOPTS_VALUE)
                        pkt->dts -= cur->first_pts;
                }
            }

            if (switch_in_drop(cur, pkt, tb)) {
                av_packet_unref(pkt);
                if (ff_check_interrupt(c->interrupt_callback))
                    return AVERROR_EXIT;
                continue;
            }

            if (defer_stream_update(s, cur, pkt)) {
                if (!c->pending_packet && !(c->pending_packet = av_packet_alloc())) {
                    av_packet_unref(pkt);
                    return AVERROR(ENOMEM);
                }
                av_packet_move_ref(c->pending_packet, pkt);
                c->pending_rep = cur;
                c->pending_time_base = tb;
                return AVERROR_EOF;
            }
            ret = update_stream_parameters(cur, pkt);
            if (ret < 0) {
                av_packet_unref(pkt);
                return ret;
            }
            if (c->multi_period &&
                (c->catalog_period_start != cur->period_start || c->catalog_dirty)) {
                struct period *p = period_at(c, cur->period_start);
                if (p && (ret = reconcile_catalog(s, p, cur)) < 0) {
                    av_packet_unref(pkt);
                    return ret;
                }
            }
            /* If we got a packet, return it */
            cur->cur_timestamp = av_rescale(pkt->pts, (int64_t)tb.num * 90000, tb.den);
            if (pkt->pts != AV_NOPTS_VALUE && cur->type != AVMEDIA_TYPE_SUBTITLE)
                c->cur_timestamp = cur->cur_timestamp;
            pkt->stream_index = cur->assoc_stream[pkt->stream_index]->index;
            return 0;
        }
        if (cur->is_restart_needed) {
            cur->cur_seg_offset = 0;
            cur->init_sec_buf_read_offset = 0;
            cur->is_restart_needed = 0;
            if (cur->input_read_done)
                cur->input_reuse = 1;
            else
                ff_format_io_close(cur->parent, &cur->input);
            ret = reopen_demux_for_component(s, cur, 1);
            if (ret < 0 && ret != AVERROR_EXIT && !c->is_live && !cur->ctx &&
                cur->cur_seq_no >= cur->last_seq_no) {
                /* The last segment number of a SegmentTemplate with a
                 * duration is computed from the duration of the
                 * presentation in whole seconds and can be one past the
                 * last segment there is. That it cannot be opened is the
                 * end of this representation, not an error of the stream:
                 * the others are read on. */
                ff_format_io_close(cur->parent, &cur->input);
                cur->inactive = 1;
                cur->ended = 1;
                av_log(s, AV_LOG_DEBUG, "No segment %"PRId64" on stream_index %d, taken as its end\n",
                       cur->cur_seq_no, cur->stream_index);
                return FFERROR_REDO;
            }
        } else if (ret == AVERROR_EOF && !c->is_live && cur->n_fragments == 1 &&
                   next_part_rep(c, cur)) {
            /* a Period that is a single file has ended: the next Period */
            ret = switch_to_next_part(cur);
            if (ret > 0) {
                cur->cur_seg_offset = 0;
                cur->init_sec_buf_read_offset = 0;
                ff_format_io_close(cur->parent, &cur->input);
                ret = reopen_demux_for_component(s, cur, 0);
            }
        } else if (ret == AVERROR_EOF) {
            close_demux_for_component(cur);
            ff_format_io_close(cur->parent, &cur->input);
            cur->inactive = 1;
            av_log(s, AV_LOG_DEBUG, "EOF on stream_index %d\n", cur->stream_index);
            /* recheck_discard_flags() does not open it again. The discard
             * flags of its streams stay as the caller set them: a seek
             * reads the representation again. */
            cur->ended = 1;
            return FFERROR_REDO;
        }
    }
    return ret;
}

static int dash_close(AVFormatContext *s)
{
    DASHContext *c = s->priv_data;
    av_packet_free(&c->pending_packet);
    free_audio_list(c);
    free_video_list(c);
    free_subtitle_list(c);
    free_period_list(&c->period_list, &c->n_period_list);
    av_dict_free(&c->avio_opts);
    ff_format_io_close(s, &c->mpd_pb);
    forget_redirect(c);
    av_freep(&c->base_url);
    return 0;
}

/* Live: the newest presentation time (ms) a seek in the Period of pls may
 * go to, as for a single Period two minBufferTime before the end of the
 * SegmentTimeline; segments of a fixed duration by the clock */
static int64_t part_live_end(DASHContext *c, struct representation *pls)
{
    int64_t end;

    if (pls->n_timelines && pls->fragment_timescale > 0)
        end = pls->period_start +
              av_rescale(get_segment_start_time_based_on_timeline(pls, 0xFFFFFFFF) -
                         pls->presentation_timeoffset, 1000, pls->fragment_timescale);
    else if (pls->fragment_duration > 0 && pls->fragment_timescale > 0)
        end = av_gettime() / 1000 - c->availability_start_time * 1000 -
              duration_live_delay(c, pls) * 1000;
    else
        return INT64_MAX;
    return av_sat_sub64(end, c->min_buffer_time > INT64_MAX / 2000 ? INT64_MAX :
                             (int64_t)c->min_buffer_time * 2000);
}

/* Seek in a manifest with several Periods: the Period of the position,
 * then the segment in it. seek_pos_msec is on the timeline of the returned
 * packets. */
static int dash_seek_multi_period(AVFormatContext *s, struct representation *pls,
                                  int64_t seek_pos_msec, int flags, int dry_run)
{
    DASHContext *c = s->priv_data;
    struct representation *src = NULL;
    struct period *target = NULL;
    int64_t t, shift = pls->ts_base;
    int changed = 0, ret;

    /* presentation time in ms: the packets were shifted by ts_base and,
     * read in segments, by first_pts_time */
    if (pls->n_fragments != 1 && c->first_pts_time != AV_NOPTS_VALUE)
        shift = av_sat_add64(shift, c->first_pts_time);
    t = av_sat_add64(seek_pos_msec, shift / 1000);

    for (int i = 0; i < c->n_period_list; i++) {
        struct period *p = c->period_list[i];
        if (!target || (p->start <= t && p->start > target->start))
            target = p;
    }
    if (target)
        src = match_context_rep(c, target, pls);
    if (!src) {
        if (pls->ctx)
            close_demux_for_component(pls);
        ff_format_io_close(pls->parent, &pls->input);
        pls->inactive = 1;
        pls->ended = 1;
        pls->unavailable = 1;
        return 0;
    }
    pls->unavailable = 0;
    if (src && src->period_start != pls->period_start) {
        ret = load_part(c, pls, src);
        if (ret < 0)
            return ret;
        changed = 1;
    }
    if (c->is_live && !next_part_rep(c, pls))
        t = FFMIN(t, part_live_end(c, pls));
    t = FFMAX(t, pls->period_start);
    pls->last_end = AV_NOPTS_VALUE;
    pls->part_checked = 0;
    pls->cur_timestamp = 0;
    pls->cur_seg_offset = 0;
    pls->init_sec_buf_read_offset = 0;
    av_log(pls->parent, AV_LOG_VERBOSE, "seek to %"PRId64" ms in the period from %"PRId64" ms\n",
           t, pls->period_start);

    if (pls->type != AVMEDIA_TYPE_SUBTITLE &&
        pls->n_fragments == 1 && !pls->init_section &&
        !pls->n_timelines && !pls->url_template && !c->is_live) {
        /* a Period that is a single file: seek in its demuxer */
        pls->cur_seq_no = 0;
        if (dry_run)
            return 0;
        if (changed || !pls->ctx) {
            ff_format_io_close(pls->parent, &pls->input);
            ret = reopen_demux_for_component(s, pls, 0);
            if (ret < 0)
                return ret;
        }
        if (t > INT64_MAX / 1000 || t < INT64_MIN / 1000)
            return AVERROR(EINVAL);
        ff_read_frame_flush(pls->ctx);
        return av_seek_frame(pls->ctx, -1, av_sat_sub64(t * 1000, pls->part_offset), flags);
    }

    if (pls->n_fragments == 1 && !dry_run)
        av_log(s, AV_LOG_VERBOSE, "single-fragment representation is not seekable; "
               "restarting it at its fragment boundary\n");
    ff_format_io_close(pls->parent, &pls->input);
    pls->cur_seq_no = part_seq_at(pls, t);
    if (!c->is_live && !pls->n_fragments)
        pls->cur_seq_no = FFMIN(pls->cur_seq_no, FFMAX(pls->last_seq_no, pls->first_seq_no));
    else if (c->is_live && !pls->n_fragments && !pls->n_timelines)
        pls->cur_seq_no = FFMAX(pls->cur_seq_no, calc_min_seg_no(s, pls)); /* not before the time shift buffer */
    return dry_run ? 0 : reopen_demux_for_component(s, pls, 0);
}

static int dash_seek(AVFormatContext *s, struct representation *pls, int64_t seek_pos_msec, int flags, int dry_run)
{
    DASHContext *c = s->priv_data;
    int ret = 0;
    int i = 0;
    int j = 0;
    int64_t duration = 0;

    pls->drop_pending = 0;
    av_log(pls->parent, AV_LOG_VERBOSE, "DASH seek pos[%"PRId64"ms] %s\n",
           seek_pos_msec, dry_run ? " (dry)" : "");

    if (c->multi_period)
        return dash_seek_multi_period(s, pls, seek_pos_msec, flags, dry_run);

    // single fragment mode
    if (pls->n_fragments == 1) {
        pls->cur_timestamp = 0;
        pls->cur_seg_offset = 0;
        if (dry_run)
            return 0;
        ff_read_frame_flush(pls->ctx);
        if (seek_pos_msec > INT64_MAX / 1000 || seek_pos_msec < INT64_MIN / 1000)
            return AVERROR(EINVAL);
        return av_seek_frame(pls->ctx, -1, seek_pos_msec * 1000, flags);
    }

    ff_format_io_close(pls->parent, &pls->input);

    // find the nearest fragment
    if (pls->n_timelines > 0 && pls->fragment_timescale > 0) {
        int64_t num = pls->first_seq_no;
        /* the packets of all representations were shifted by first_pts_time (AV_TIME_BASE) */
        if (c->first_pts_time != AV_NOPTS_VALUE)
            seek_pos_msec = av_sat_add64(seek_pos_msec,
                av_rescale_q(c->first_pts_time, AV_TIME_BASE_Q, (AVRational){1, 1000}));

        if(c->is_live)
        {
            /* don't allow to jump after last available segment */
            int64_t seek_limit = av_sat_sub64(
                av_rescale(get_segment_start_time_based_on_timeline(pls, 0xFFFFFFFF),
                           1000, pls->fragment_timescale),
                c->min_buffer_time > INT64_MAX / 2000 ? INT64_MAX :
                (int64_t)c->min_buffer_time * 2000);

            if( seek_limit < seek_pos_msec )
            {
                seek_pos_msec = seek_limit;
            }
        }

        av_log(pls->parent, AV_LOG_VERBOSE, "dash_seek with SegmentTimeline start n_timelines[%d] "
               "last_seq_no[%"PRId64"].\n",
               (int)pls->n_timelines, (int64_t)pls->last_seq_no);
        for (i = 0; i < pls->n_timelines; i++) {
            if (pls->timelines[i]->starttime > 0) {
                duration = pls->timelines[i]->starttime;
            }
            duration += pls->timelines[i]->duration;
            /* the end of a segment rounded up: rounded down, a position in
             * its last millisecond would be taken for the next segment */
            if (seek_pos_msec < av_rescale_rnd(duration, 1000, pls->fragment_timescale, AV_ROUND_UP)) {
                goto set_seq_num;
            }
            for (j = 0; j < pls->timelines[i]->repeat; j++) {
                duration += pls->timelines[i]->duration;
                num++;
                if (seek_pos_msec < av_rescale_rnd(duration, 1000, pls->fragment_timescale, AV_ROUND_UP)) {
                    goto set_seq_num;
                }
            }
            num++;
        }

set_seq_num:
        pls->cur_seq_no = num > pls->last_seq_no ? pls->last_seq_no : num;
        av_log(pls->parent, AV_LOG_VERBOSE, "dash_seek with SegmentTimeline end cur_seq_no[%"PRId64"].\n",
               (int64_t)pls->cur_seq_no);
    } else if (pls->fragment_duration > 0) {
        pls->cur_seq_no = av_sat_add64(pls->first_seq_no,
            av_rescale_rnd(seek_pos_msec, pls->fragment_timescale, 1000, AV_ROUND_DOWN) /
            pls->fragment_duration);
        pls->cur_seq_no = FFMAX(pls->cur_seq_no, pls->first_seq_no);
    } else {
        av_log(pls->parent, AV_LOG_ERROR, "dash_seek missing timeline or fragment_duration\n");
        pls->cur_seq_no = pls->first_seq_no;
    }
    pls->cur_timestamp = 0;
    pls->cur_seg_offset = 0;
    pls->init_sec_buf_read_offset = 0;
    ret = dry_run ? 0 : reopen_demux_for_component(s, pls, 0);

    return ret;
}

/* Seek one representation. A closed one is only positioned (dry run) and
 * opened when its streams are selected, with one exception: a representation
 * that was closed because it was read to its end, and whose streams the
 * caller still wants, is read again from the new position. A player that
 * buffers ahead reaches the end of a short stream long before it has played
 * it; its seeks must not be answered with the end of the stream. */
static int seek_representation(AVFormatContext *s, struct representation *pls,
                               int64_t seek_pos_msec, int flags)
{
    int dry_run = !pls->ctx;
    int ret;

    if (dry_run && pls->ended) {
        int needed = !pls->nb_assoc_stream;

        for (int j = 0; j < pls->nb_assoc_stream; j++)
            needed |= pls->assoc_stream[j]->discard < AVDISCARD_ALL;
        pls->ended = 0;
        if (needed) {
            pls->cur_seg_offset = 0;
            pls->init_sec_buf_read_offset = 0;
            pls->is_restart_needed = 0;
            if (pls->n_fragments == 1) {
                /* a single file is seeked in its demuxer, which is gone */
                ret = reopen_demux_for_component(s, pls, 0);
                if (ret < 0)
                    return ret;
            }
            dry_run = 0;
        }
    }
    ret = dash_seek(s, pls, seek_pos_msec, flags, dry_run);
    if (!dry_run && ret >= 0 && pls->ctx)
        pls->inactive = 0;
    return ret;
}

static int dash_read_seek(AVFormatContext *s, int stream_index, int64_t timestamp, int flags)
{
    int ret = 0, i;
    DASHContext *c = s->priv_data;
    struct period *target = NULL;
    int64_t seek_pos_msec = av_rescale_q_rnd(timestamp,
                                           s->streams[stream_index]->time_base,
                                           (AVRational){1, 1000},
                                           flags & AVSEEK_FLAG_BACKWARD ?
                                           AV_ROUND_DOWN : AV_ROUND_UP);
    if ((flags & AVSEEK_FLAG_BYTE))
        return AVERROR(ENOSYS);

    if (c->is_live && (!c->is_startover || c->time_shift_buffer_depth <=0) )
    {
        return AVERROR(ENOSYS);
    }

    if (c->multi_period) {
        struct representation *ref = NULL;
        int64_t t = seek_pos_msec;
        struct representation **lists[] = { c->videos, c->audios, c->subtitles };
        int counts[] = { c->n_videos, c->n_audios, c->n_subtitles };
        for (int l = 0; l < 3 && !ref; l++)
            for (int j = 0; j < counts[l] && !ref; j++)
                for (int k = 0; k < lists[l][j]->nb_assoc_stream; k++)
                    if (lists[l][j]->assoc_stream[k]->index == stream_index) {
                        ref = lists[l][j];
                        break;
                    }
        if (ref) {
            t = av_sat_add64(t, ref->ts_base / 1000);
            if (ref->n_fragments != 1 && c->first_pts_time != AV_NOPTS_VALUE)
                t = av_sat_add64(t, c->first_pts_time / 1000);
        }
        for (i = 0; i < c->n_period_list; i++) {
            struct period *p = c->period_list[i];
            if (!target || (p->start <= t && p->start > target->start))
                target = p;
        }
    }

    c->pending_rep = NULL;
    if (c->pending_packet)
        av_packet_unref(c->pending_packet);

    /* Seek in discarded streams with dry_run=1 to avoid reopening them */
    for (i = 0; i < c->n_videos; i++) {
        if (!ret)
            ret = seek_representation(s, c->videos[i], seek_pos_msec, flags);
    }
    for (i = 0; i < c->n_audios; i++) {
        if (!ret)
            ret = seek_representation(s, c->audios[i], seek_pos_msec, flags);
    }
    for (i = 0; i < c->n_subtitles; i++) {
        if (!ret)
            ret = seek_representation(s, c->subtitles[i], seek_pos_msec, flags);
    }
    if (!ret) {
        c->cur_timestamp = av_rescale(seek_pos_msec, 90, 1);
        if (target)
            ret = reconcile_catalog(s, target, NULL);
    }

    return ret;
}

static int dash_probe(const AVProbeData *p)
{
    if (!av_stristr(p->buf, "<MPD"))
        return 0;

    if (av_stristr(p->buf, "dash:profile:isoff-on-demand:2011") ||
        av_stristr(p->buf, "dash:profile:isoff-live:2011") ||
        av_stristr(p->buf, "dash:profile:isoff-live:2012") ||
        av_stristr(p->buf, "dash:profile:isoff-main:2011") ||
        av_stristr(p->buf, "3GPP:PSS:profile:DASH1")) {
        return AVPROBE_SCORE_MAX;
    }
    if (av_stristr(p->buf, "dash:profile")) {
        return AVPROBE_SCORE_MAX;
    }

    return 0;
}

#define OFFSET(x) offsetof(DASHContext, x)
#define FLAGS AV_OPT_FLAG_DECODING_PARAM
static const AVOption dash_options[] = {
    {"allowed_extensions", "List of file extensions that dash is allowed to access",
        OFFSET(allowed_extensions), AV_OPT_TYPE_STRING,
        {.str = "aac,m4a,m4s,m4v,mov,mp4,webm,ts"},
        INT_MIN, INT_MAX, FLAGS},
    {"audio_rep_index", "audio representation index to be used",
        OFFSET(audio_rep_index), AV_OPT_TYPE_INT, {.i64 = -1}, INT_MIN, INT_MAX, FLAGS},
    {"video_rep_index", "video representation index to be used",
        OFFSET(video_rep_index), AV_OPT_TYPE_INT, {.i64 = -1}, INT_MIN, INT_MAX, FLAGS},
    { "cenc_decryption_key", "Media default decryption key (hex)", OFFSET(cenc_decryption_key), AV_OPT_TYPE_STRING, {.str = NULL}, INT_MIN, INT_MAX, .flags = FLAGS },
    { "cenc_decryption_keys", "Media decryption keys by KID (hex)", OFFSET(cenc_decryption_keys), AV_OPT_TYPE_STRING, {.str = NULL}, INT_MIN, INT_MAX, .flags = FLAGS },
    { "cenc_decryption_video_key", "Media decryption video key scheme_cenc (hex)", OFFSET(cenc_decryption_video_key), AV_OPT_TYPE_STRING, {.str = NULL}, INT_MIN, INT_MAX, .flags = FLAGS },
    { "cenc_decryption_audio_key", "Media decryption audio key scheme_cenc (hex)", OFFSET(cenc_decryption_audio_key), AV_OPT_TYPE_STRING, {.str = NULL}, INT_MIN, INT_MAX, .flags = FLAGS },
    { "cenc_decryption_key_url", "URL that is opened for the key of a KID cenc_decryption_keys does not have ({kid}, {type}, {pssh}; see decryption_key_url of the mov demuxer)",
        OFFSET(cenc_decryption_key_url), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, .flags = FLAGS },
    { "live_delay", "distance to the live edge in seconds when starting a live stream (0 = automatic)", OFFSET(live_delay), AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 3600, .flags = FLAGS },
    { "dash_subtitle_default_discard", "Initially discard all subtitle representations until selected by the caller", OFFSET(subtitle_default_discard), AV_OPT_TYPE_BOOL, { .i64 = 0 }, 0, 1, .flags = FLAGS },
    { "dash_open_on_demand", "List the representations from the manifest and open only those the caller selects (AVStream.discard, all start with AVDISCARD_ALL)", OFFSET(open_on_demand), AV_OPT_TYPE_BOOL, { .i64 = 0 }, 0, 1, .flags = FLAGS },
    { "http_persistent", "Use persistent HTTP connections", OFFSET(http_persistent), AV_OPT_TYPE_BOOL, { .i64 = 1 }, 0, 1, .flags = FLAGS },
    { "fake_last_subtitle", "Insert fake last subtitle to prevent subtitle stream end befor audio/video", OFFSET(fake_last_subtitle), AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 1, .flags = FLAGS },
    { "max_reload", "Maximum number of manifest reloads in get_current_fragment() before giving up",
        OFFSET(max_reload), AV_OPT_TYPE_INT, { .i64 = 100 }, 0, INT_MAX, FLAGS },
    { "url_add_query", "query string to add to the url of every segment (e.g. an access token)",
        OFFSET(url_add_query), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, FLAGS },
    { "inherit_manifest_query", "add the query of the manifest url to the url of every segment",
        OFFSET(inherit_manifest_query), AV_OPT_TYPE_BOOL, { .i64 = 0 }, 0, 1, FLAGS },
    {NULL}
};

static const AVClass dash_class = {
    .class_name = "dash",
    .item_name  = av_default_item_name,
    .option     = dash_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFInputFormat ff_dash_demuxer = {
    .p.name         = "dash",
    .p.long_name    = NULL_IF_CONFIG_SMALL("Dynamic Adaptive Streaming over HTTP"),
    .p.priv_class   = &dash_class,
    .p.flags        = AVFMT_NO_BYTE_SEEK,
    .priv_data_size = sizeof(DASHContext),
    .flags_internal = FF_INFMT_FLAG_INIT_CLEANUP,
    .read_probe     = dash_probe,
    .read_header    = dash_read_header,
    .read_packet    = dash_read_packet,
    .read_close     = dash_close,
    .read_seek      = dash_read_seek,
};
