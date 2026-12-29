/* This file is part of FFmpeg, licensed under the GNU LGPL version 2.1 or later. */
#include "libavutil/avassert.h"
#include "libavutil/adler32.h"
#include "libavutil/intreadwrite.h"
#include "libavformat/dashdec.c"

static int64_t deadline;

static int interrupted(void *opaque)
{
    return deadline && av_gettime_relative() >= deadline;
}

static int parameters_test(void)
{
    AVFormatContext *outer = avformat_alloc_context();
    AVFormatContext *inner = avformat_alloc_context();
    AVPacket *pkt = av_packet_alloc();
    AVStream *out, *in, *association[1];
    AVCodecParameters *snapshot[1];
    struct representation rep = { 0 };
    const AVDictionaryEntry *generation;
    size_t size;
    uint8_t *side;

    av_assert0(outer && inner && pkt);
    out = avformat_new_stream(outer, NULL);
    in = avformat_new_stream(inner, NULL);
    av_assert0(out && in);
    in->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    in->codecpar->codec_id = AV_CODEC_ID_H264;
    in->codecpar->extradata = av_mallocz(2 + AV_INPUT_BUFFER_PADDING_SIZE);
    av_assert0(in->codecpar->extradata);
    in->codecpar->extradata_size = 2;
    in->codecpar->extradata[0] = 1;
    av_assert0(avcodec_parameters_copy(out->codecpar, in->codecpar) >= 0);
    snapshot[0] = avcodec_parameters_alloc();
    av_assert0(snapshot[0]);
    av_assert0(avcodec_parameters_copy(snapshot[0], in->codecpar) >= 0);
    association[0] = out;
    rep.parent = outer;
    rep.ctx = inner;
    rep.assoc_stream = association;
    rep.inner_codecpar = snapshot;
    rep.nb_assoc_stream = 1;
    in->time_base = (AVRational){ 1, 1000 };
    in->avg_frame_rate = (AVRational){ 1000, 1 };
#if FF_API_R_FRAME_RATE
    in->r_frame_rate = (AVRational){ 1000, 1 };
#endif
    sync_stream_frame_rate(&rep, out, in, 1, 0);
    av_assert0(!out->avg_frame_rate.num);
#if FF_API_R_FRAME_RATE
    av_assert0(!out->r_frame_rate.num);
#endif
    out->avg_frame_rate = (AVRational){ 25, 1 };
#if FF_API_R_FRAME_RATE
    out->r_frame_rate = (AVRational){ 25, 1 };
#endif
    av_assert0(av_dict_set_int(&out->metadata, "dash_generation", 0, 0) >= 0);
    ffstream(out)->need_context_update = 0;
    av_assert0(update_stream_parameters(&rep, pkt) == 0);
    av_assert0(!ffstream(out)->need_context_update);

    in->codecpar->codec_id = AV_CODEC_ID_HEVC;
    in->codecpar->extradata[0] = 2;
    av_assert0(update_stream_parameters(&rep, pkt) == 0);
    av_assert0(out->codecpar->codec_id == AV_CODEC_ID_HEVC);
    av_assert0(!av_cmp_q(out->avg_frame_rate, (AVRational){ 25, 1 }));
#if FF_API_R_FRAME_RATE
    av_assert0(!av_cmp_q(out->r_frame_rate, (AVRational){ 25, 1 }));
#endif
    av_assert0(out->codecpar->extradata[0] == 2);
    av_assert0(ffstream(out)->need_context_update);
    side = av_packet_get_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, &size);
    av_assert0(side && size == 2 && side[0] == 2);
    av_assert0(out->event_flags & AVSTREAM_EVENT_FLAG_METADATA_UPDATED);
    av_assert0(outer->event_flags & AVFMT_EVENT_FLAG_METADATA_UPDATED);
    generation = av_dict_get(out->metadata, "dash_generation", NULL, 0);
    av_assert0(generation && !strcmp(generation->value, "1"));

    av_packet_free_side_data(pkt);
    ffstream(out)->need_context_update = 0;
    av_assert0(update_stream_parameters(&rep, pkt) == 0);
    av_assert0(!ffstream(out)->need_context_update && !pkt->side_data_elems);
    in->codecpar->extradata[1] = 3;
    av_assert0(update_stream_parameters(&rep, pkt) == 0);
    side = av_packet_get_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, &size);
    av_assert0(side && size == 2 && side[1] == 3);
    generation = av_dict_get(out->metadata, "dash_generation", NULL, 0);
    av_assert0(generation && !strcmp(generation->value, "2"));

    rep.framerate = (AVRational){ 30000, 1001 };
    av_assert0(update_stream_parameters(&rep, pkt) == 0);
    av_assert0(!av_cmp_q(out->avg_frame_rate, rep.framerate));
#if FF_API_R_FRAME_RATE
    av_assert0(!av_cmp_q(out->r_frame_rate, rep.framerate));
#endif
    rep.framerate = (AVRational){ 0, 1 };
    rep.period_start = 1000;
    av_assert0(update_stream_parameters(&rep, pkt) == 0);
    av_assert0(!av_cmp_q(out->avg_frame_rate, (AVRational){ 30000, 1001 }));
#if FF_API_R_FRAME_RATE
    av_assert0(!av_cmp_q(out->r_frame_rate, (AVRational){ 30000, 1001 }));
#endif
    in->avg_frame_rate = (AVRational){ 24, 1 };
#if FF_API_R_FRAME_RATE
    in->r_frame_rate = (AVRational){ 24, 1 };
#endif
    rep.period_start = 2000;
    av_assert0(update_stream_parameters(&rep, pkt) == 0);
    av_assert0(!av_cmp_q(out->avg_frame_rate, (AVRational){ 24, 1 }));
#if FF_API_R_FRAME_RATE
    av_assert0(!av_cmp_q(out->r_frame_rate, (AVRational){ 24, 1 }));
#endif

    {
        DASHContext dash = { 0 };
        PacketListEntry queued = { 0 };
        outer->priv_data = &dash;
        ffformatcontext(outer)->packet_buffer.head = &queued;
        in->codecpar->codec_id = AV_CODEC_ID_H264;
        queued.pkt.stream_index = out->index + 1;
        av_assert0(!defer_stream_update(outer, &rep, pkt));
        queued.pkt.stream_index = out->index;
        av_assert0(defer_stream_update(outer, &rep, pkt));
        queued.pkt.stream_index = out->index + 1;
        dash.multi_period = 1;
        dash.catalog_period_start = 1000;
        av_assert0(defer_stream_update(outer, &rep, pkt));
        ffformatcontext(outer)->packet_buffer.head = NULL;
        outer->priv_data = NULL;
    }

    av_packet_free(&pkt);
    avcodec_parameters_free(&snapshot[0]);
    avformat_free_context(inner);
    avformat_free_context(outer);
    return 0;
}

static void match_test(void)
{
    char same[] = "same", other[] = "other", eng[] = "en", cze[] = "cs";
    char main_role[] = "main", commentary[] = "commentary";
    struct representation en = { .type = AVMEDIA_TYPE_AUDIO,
                                 .match_id = same, .match_lang = eng };
    struct representation cs = { .type = AVMEDIA_TYPE_AUDIO,
                                 .id = same, .lang = cze };
    struct representation en2 = { .type = AVMEDIA_TYPE_AUDIO,
                                  .id = other, .lang = eng };
    struct representation *audios[] = { &cs, &en2 };
    struct representation *tracks[] = { &en };
    struct period first = { .start = 1000, .n_audios = 1, .audios = audios };
    struct period second = { .start = 2000, .n_audios = 2, .audios = audios };
    struct period *periods[] = { &first, &second };
    DASHContext c = { .multi_period = 1, .n_period_list = 2, .period_list = periods,
                      .audios = tracks, .n_audios = 1 };

    av_assert0(!match_rep(&first, &en, tracks, 1));
    av_assert0(match_rep(&second, &en, tracks, 1) == &en2);
    av_assert0(!next_part_rep(&c, &en));
    en.match_role = main_role;
    en2.role = commentary;
    second.mapped[1] = 0;
    av_assert0(!match_rep(&second, &en, tracks, 1));
    en2.role = main_role;
    second.mapped[1] = 0;
    av_assert0(match_rep(&second, &en, tracks, 1) == &en2);
    en.match_lang = NULL;
    en2.lang = NULL;
    second.mapped[1] = 0;
    av_assert0(match_rep(&second, &en, tracks, 1) == &en2);
}

static void codec_match_test(void)
{
    char avc1[] = "avc1.640028", avc3[] = "avc3.640028";
    char hvc1[] = "hvc1.1.6", hev1[] = "hev1.1.6";
    struct representation avc = { .type = AVMEDIA_TYPE_VIDEO, .codecs = avc1,
                                  .bandwidth = 100, .track_rank = 0 };
    struct representation hevc = { .type = AVMEDIA_TYPE_VIDEO, .codecs = hvc1,
                                   .bandwidth = 200, .track_rank = 1 };
    struct representation next_hevc = { .type = AVMEDIA_TYPE_VIDEO, .codecs = hev1,
                                        .bandwidth = 80 };
    struct representation next_avc = { .type = AVMEDIA_TYPE_VIDEO, .codecs = avc3,
                                       .bandwidth = 210 };
    struct representation forced_hevc = { .type = AVMEDIA_TYPE_VIDEO, .codecs = hvc1,
                                          .bandwidth = 80 };
    struct representation *tracks[] = { &avc, &hevc };
    struct representation *mixed[] = { &next_hevc, &next_avc };
    struct representation *forced[] = { &forced_hevc };
    struct period mixed_period = { .videos = mixed, .n_videos = 2 };
    struct period forced_period = { .videos = forced, .n_videos = 1 };
    struct representation refreshed_hevc = { .type = AVMEDIA_TYPE_VIDEO, .codecs = hev1,
                                             .bandwidth = 80 };
    struct representation refreshed_avc = { .type = AVMEDIA_TYPE_VIDEO, .codecs = avc3,
                                            .bandwidth = 210 };
    struct representation *refreshed[] = { &refreshed_hevc, &refreshed_avc };
    struct period refreshed_period = { .videos = refreshed, .n_videos = 2 };

    av_assert0(match_rep(&mixed_period, &avc, tracks, 2) == &next_avc);
    av_assert0(match_rep(&mixed_period, &hevc, tracks, 2) == &next_hevc);
    avc.codecs = hvc1; /* One reader has already crossed the boundary. */
    av_assert0(match_rep(&mixed_period, &avc, tracks, 2) == &next_avc);
    map_period_tracks(&refreshed_period, &mixed_period, AVMEDIA_TYPE_VIDEO, tracks, 2);
    av_assert0(match_rep(&refreshed_period, &avc, tracks, 2) == &refreshed_avc);
    av_assert0(match_rep(&refreshed_period, &hevc, tracks, 2) == &refreshed_hevc);
    avc.codecs = avc1;
    av_assert0(match_rep(&forced_period, &avc, tracks, 1) == &forced_hevc);
}

static const char *metadata_value(const AVDictionary *metadata, const char *key)
{
    const AVDictionaryEntry *e = av_dict_get(metadata, key, NULL, 0);
    return e ? e->value : "";
}

static int catalog_test(AVFormatContext **ps, const char *url)
{
    AVPacket *pkt = av_packet_alloc();
    AVFormatContext *s;
    int last_period = -1, selected = -1, cs_high = -1, en = -1, pt = -1;
    int seen[5] = { 0 }, packets[5] = { 0 };
    int64_t last_generation = -1, en_generation = -1;
    int ret;

    av_assert0(pkt);
    ret = avformat_open_input(ps, url, NULL, NULL);
    if (ret < 0)
        goto end;
    s = *ps;
    av_assert0(s->nb_streams == 2);
    av_assert0(!strcmp(metadata_value(s->metadata, "dash_catalog_generation"), "0"));
    for (int i = 0; i < s->nb_streams; i++)
        if (s->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
            s->streams[i]->discard = AVDISCARD_ALL;
    for (int i = 0; i < 4000 && (ret = av_read_frame(s, pkt)) >= 0; i++) {
        int period = atoi(metadata_value(s->metadata, "dash_period_start")) / 1000;
        int64_t generation = strtoll(metadata_value(s->metadata, "dash_catalog_generation"), NULL, 10);
        av_assert0(period >= 0 && period < 5 && period >= last_period);
        if (period != last_period) {
            int counts[4] = { 0 }, high = -1, current_en = -1, current_pt = -1;
            av_assert0(period == last_period + 1 && generation > last_generation);
            for (int j = 0; j < s->nb_streams; j++) {
                AVStream *st = s->streams[j];
                const char *lang, *available, *bitrate;
                if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
                    continue;
                lang = metadata_value(st->metadata, "language");
                available = metadata_value(st->metadata, "dash_available");
                bitrate = metadata_value(st->metadata, "variant_bitrate");
                av_assert0(!strcmp(available, "0") || !strcmp(available, "1"));
                av_assert0(*metadata_value(st->metadata, "dash_generation"));
                if (!strcmp(lang, "en")) {
                    current_en = j;
                    if (!strcmp(available, "1")) counts[0]++;
                } else if (!strcmp(lang, "cs")) {
                    if (!strcmp(bitrate, "192000")) high = j;
                    if (!strcmp(available, "1")) counts[1]++;
                } else if (!strcmp(lang, "sk")) {
                    if (!strcmp(available, "1")) counts[2]++;
                } else if (!strcmp(lang, "pt")) {
                    current_pt = j;
                    if (!strcmp(available, "1")) counts[3]++;
                }
                st->discard = AVDISCARD_ALL;
            }
            av_assert0(counts[0] == (period != 3));
            av_assert0(counts[1] == (period == 1 || period == 2 || period == 4 ? 2 : 0));
            av_assert0(counts[2] == (period == 1 || period == 2 || period == 4));
            av_assert0(counts[3] == (period == 3));
            av_assert0(current_en >= 0);
            if (en < 0) en = current_en;
            av_assert0(en == current_en);
            if (period == 1) cs_high = high;
            if (period == 1 || period == 2 || period == 4)
                av_assert0(high == cs_high && high >= 0);
            if (period == 3) pt = current_pt;
            if (period == 3 || period == 4) {
                int64_t value = strtoll(metadata_value(s->streams[en]->metadata, "dash_generation"), NULL, 10);
                av_assert0(value > en_generation);
                en_generation = value;
            }
            selected = period == 0 ? -1 : period == 3 ? pt : cs_high;
            if (selected >= 0)
                s->streams[selected]->discard = AVDISCARD_DEFAULT;
            printf("catalog=%d generation=%"PRId64" streams=%u\n", period, generation, s->nb_streams);
            seen[period] = 1;
            last_period = period;
            last_generation = generation;
        }
        if (s->streams[pkt->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            av_assert0(pkt->stream_index == selected);
            packets[period]++;
        }
        av_packet_unref(pkt);
    }
    av_assert0(ret == AVERROR_EOF);
    for (int i = 0; i < 5; i++)
        av_assert0(seen[i] && (!i || packets[i]));
    ret = 0;
end:
    av_packet_free(&pkt);
    return ret;
}

static int catalog_refresh_test(AVFormatContext **ps, const char *url)
{
    AVFormatContext *s;
    DASHContext *c;
    int cs_index = -1, pt_index = -1;
    int64_t generation = 0;
    int ret = avformat_open_input(ps, url, NULL, NULL);
    if (ret < 0)
        return ret;
    s = *ps;
    c = s->priv_data;
    av_assert0(c->is_live && !c->multi_period && s->nb_streams == 2);
    for (int i = 0; i < s->nb_streams; i++)
        if (s->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
            s->streams[i]->discard = AVDISCARD_ALL;
    for (int step = 1; step <= 6; step++) {
        struct period *p;
        int cs_available = -1, pt_available = -1;
        c->playlist_load_time = 0;
        av_assert0(refresh_manifest(s) == 0);
        av_assert0(c->multi_period && c->catalog_dirty);
        p = period_at(c, c->catalog_period_start);
        if (p)
            av_assert0(reconcile_catalog(s, p, NULL) == 0);
        for (int i = 0; i < s->nb_streams; i++) {
            AVStream *st = s->streams[i];
            const char *lang = metadata_value(st->metadata, "language");
            if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
                continue;
            if (!strcmp(lang, "cs")) {
                if (cs_index < 0) cs_index = i;
                av_assert0(cs_index == i);
                cs_available = atoi(metadata_value(st->metadata, "dash_available"));
            } else if (!strcmp(lang, "pt")) {
                if (pt_index < 0) pt_index = i;
                av_assert0(pt_index == i);
                pt_available = atoi(metadata_value(st->metadata, "dash_available"));
            }
        }
        if (step <= 4) {
            int64_t next = strtoll(metadata_value(s->metadata, "dash_catalog_generation"), NULL, 10);
            av_assert0(cs_index >= 0 && cs_available == (step < 4));
            av_assert0(pt_index < 0 && !strcmp(metadata_value(s->metadata, "dash_period_start"), "0"));
            if (step == 1 || step == 4)
                av_assert0(next > generation);
            else
                av_assert0(next == generation);
            generation = next;
        } else if (step == 5) {
            av_assert0(!p && pt_index < 0);
            av_assert0(avformat_seek_file(s, -1, INT64_MIN, 1250000, INT64_MAX, 0) >= 0);
            av_assert0(!strcmp(metadata_value(s->metadata, "dash_period_start"), "1000"));
            for (int i = 0; i < s->nb_streams; i++)
                if (!strcmp(metadata_value(s->streams[i]->metadata, "language"), "pt"))
                    pt_index = i;
            av_assert0(pt_index >= 0 &&
                       !strcmp(metadata_value(s->streams[pt_index]->metadata, "dash_available"), "1"));
        } else {
            av_assert0(!c->is_live && pt_index >= 0 && pt_available == 1);
        }
    }
    puts("result=0");
    return 0;
}

/* An advert Period and the programme after it. The first reload has no
 * duration any more and gives both Periods the same start, the second one
 * has the right start of the programme. */
static int ad_break_test(AVFormatContext **ps, const char *url)
{
    AVFormatContext *s;
    DASHContext *c;
    AVPacket *pkt = av_packet_alloc();
    int packets = 0, ret;
    double last = 0;

    av_assert0(pkt);
    ret = avformat_open_input(ps, url, NULL, NULL);
    if (ret < 0)
        goto end;
    s = *ps;
    c = s->priv_data;
    av_assert0(c->is_live && c->multi_period);
    ret = av_read_frame(s, pkt);
    if (ret < 0)
        goto end;
    av_packet_unref(pkt);
    for (int step = 0; step < 2; step++) {
        double until = step ? 8.5 : 3;

        c->playlist_load_time = 0;
        ret = refresh_manifest(s);
        printf("reload=%d result=%d\n", step + 1, ret);
        if (ret < 0)
            goto end;
        while (last < until) {
            double t;

            ret = av_read_frame(s, pkt);
            if (ret < 0)
                goto end;
            t = pkt->pts * av_q2d(s->streams[pkt->stream_index]->time_base);
            av_packet_unref(pkt);
            /* no gap: neither in the advert nor on the way out of it */
            av_assert0(t < last + 0.2);
            last = FFMAX(last, t);
            packets++;
        }
    }
    printf("packets=%d last=%.3f result=0\n", packets, last);
    ret = 0;
end:
    av_packet_free(&pkt);
    return ret;
}

static int mixed_codec_refresh_test(AVFormatContext **ps, const char *url)
{
    AVFormatContext *s;
    DASHContext *c;
    AVPacket *pkt = av_packet_alloc();
    int ret, en = -1, cs = -1, changed = 0;
    int64_t generation, stream_generation;

    av_assert0(pkt);
    ret = avformat_open_input(ps, url, NULL, NULL);
    if (ret < 0)
        goto end;
    s = *ps;
    c = s->priv_data;
    av_assert0(c->is_live && s->nb_streams == 1);
    en = 0;
    ret = av_read_frame(s, pkt);
    if (ret < 0)
        goto end;
    av_assert0(pkt->stream_index == en &&
               s->streams[en]->codecpar->codec_id == AV_CODEC_ID_AAC);
    av_packet_unref(pkt);
    generation = strtoll(metadata_value(s->metadata, "dash_catalog_generation"), NULL, 10);
    stream_generation = strtoll(metadata_value(s->streams[en]->metadata, "dash_generation"), NULL, 10);

    for (int step = 0; step < 2; step++) {
        c->playlist_load_time = 0;
        av_assert0(refresh_manifest(s) == 0 && c->multi_period && c->catalog_dirty);
        av_assert0(av_gettime() / 1000 - c->availability_start_time * 1000 < 60000);
        ret = av_read_frame(s, pkt);
        if (ret < 0)
            goto end;
        av_assert0(pkt->stream_index == en && s->nb_streams == 1);
        av_assert0(s->streams[en]->codecpar->codec_id == AV_CODEC_ID_AAC);
        av_assert0(!strcmp(metadata_value(s->metadata, "dash_period_start"), "0"));
        av_assert0(strtoll(metadata_value(s->metadata, "dash_catalog_generation"), NULL, 10) == generation);
        av_assert0(strtoll(metadata_value(s->streams[en]->metadata, "dash_generation"), NULL, 10) == stream_generation);
        av_packet_unref(pkt);
    }

    /* Advance the simulated live edge after checking the future announcement. */
    c->availability_start_time = av_gettime() / AV_TIME_BASE - 100;
    for (int i = 0; i < 500; i++) {
        ret = av_read_frame(s, pkt);
        if (ret < 0)
            goto end;
        av_assert0(pkt->stream_index == en);
        if (!strcmp(metadata_value(s->metadata, "dash_period_start"), "60000")) {
            AVStream *st = s->streams[en];
            av_assert0(st->codecpar->codec_id == AV_CODEC_ID_AC3 &&
                       st->codecpar->sample_rate == 48000 &&
                       st->codecpar->ch_layout.nb_channels == 2);
            av_assert0(!strcmp(metadata_value(st->metadata, "dash_available"), "1") &&
                       !strcmp(metadata_value(st->metadata, "dash_period_start"), "60000") &&
                       !strcmp(metadata_value(st->metadata, "language"), "en") &&
                       !strcmp(metadata_value(st->metadata, "id"), "audio-1"));
            av_assert0(strtoll(metadata_value(st->metadata, "dash_generation"), NULL, 10) > stream_generation);
            av_assert0(s->nb_streams == 2);
            cs = 1;
            st = s->streams[cs];
            av_assert0(st->codecpar->codec_id == AV_CODEC_ID_EAC3 &&
                       st->discard == AVDISCARD_ALL &&
                       !strcmp(metadata_value(st->metadata, "dash_available"), "1") &&
                       !strcmp(metadata_value(st->metadata, "dash_period_start"), "60000") &&
                       !strcmp(metadata_value(st->metadata, "language"), "cs"));
            av_assert0(strtoll(metadata_value(s->metadata, "dash_catalog_generation"), NULL, 10) > generation);
            generation = strtoll(metadata_value(s->metadata, "dash_catalog_generation"), NULL, 10);
            stream_generation = strtoll(metadata_value(s->streams[en]->metadata, "dash_generation"), NULL, 10);
            changed = 1;
        } else {
            av_assert0(s->nb_streams == 1 &&
                       s->streams[en]->codecpar->codec_id == AV_CODEC_ID_AAC);
        }
        av_packet_unref(pkt);
        if (changed)
            break;
    }
    av_assert0(changed && cs >= 0);

    c->playlist_load_time = 0;
    av_assert0(refresh_manifest(s) == 0 && c->catalog_dirty);
    c->availability_start_time = av_gettime() / AV_TIME_BASE - 100;
    ret = av_read_frame(s, pkt);
    if (ret < 0)
        goto end;
    av_assert0(pkt->stream_index == en && s->nb_streams == 2 &&
               s->streams[en]->codecpar->codec_id == AV_CODEC_ID_AC3 &&
               s->streams[cs]->codecpar->codec_id == AV_CODEC_ID_EAC3 &&
               !strcmp(metadata_value(s->streams[cs]->metadata, "dash_available"), "1"));
    av_assert0(strtoll(metadata_value(s->metadata, "dash_catalog_generation"), NULL, 10) == generation);
    av_assert0(strtoll(metadata_value(s->streams[en]->metadata, "dash_generation"), NULL, 10) == stream_generation);
    ret = 0;
end:
    av_packet_free(&pkt);
    return ret;
}

static int single_file_period_seek_test(AVFormatContext **ps, const char *url)
{
    const int64_t targets[] = { 9000000, 2500000, 12000000 };
    AVPacket *pkt = av_packet_alloc();
    int ret = avformat_open_input(ps, url, NULL, NULL);
    av_assert0(pkt);
    if (ret < 0)
        goto end;
    for (int i = 0; i < FF_ARRAY_ELEMS(targets); i++) {
        int seen = 0;
        av_assert0(avformat_seek_file(*ps, -1, INT64_MIN, targets[i], INT64_MAX, 0) >= 0);
        for (int n = 0; n < 1000 && seen != 3; n++) {
            AVStream *stream;
            int kind;
            int64_t pts, tolerance;
            av_assert0(av_read_frame(*ps, pkt) >= 0);
            stream = (*ps)->streams[pkt->stream_index];
            kind = stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO ? 1 :
                   stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO ? 2 : 0;
            if (kind && !(seen & kind)) {
                pts = av_rescale_q(pkt->pts, stream->time_base, AV_TIME_BASE_Q);
                tolerance = kind == 1 ? 1100000 : 100000;
                printf("target=%"PRId64" type=%d first=%"PRId64" checksum=%"PRIu32"\n",
                       targets[i], kind, pts, av_adler32_update(1, pkt->data, pkt->size));
                av_assert0(pts >= targets[i] - tolerance && pts <= targets[i] + 100000);
                seen |= kind;
            }
            av_packet_unref(pkt);
        }
        av_assert0(seen == 3);
    }
    for (int i = 0; i < 2; i++) {
        int audio = -1, found = 0;
        int64_t target = i ? 9000000 : 2500000;
        for (int j = 0; j < (*ps)->nb_streams; j++)
            if ((*ps)->streams[j]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
                audio = j;
        av_assert0(audio >= 0);
        (*ps)->streams[audio]->discard = AVDISCARD_ALL;
        for (int n = 0; n < 10; n++) {
            av_assert0(av_read_frame(*ps, pkt) >= 0);
            av_packet_unref(pkt);
        }
        av_assert0(avformat_seek_file(*ps, -1, INT64_MIN, target, INT64_MAX, 0) >= 0);
        (*ps)->streams[audio]->discard = AVDISCARD_DEFAULT;
        for (int n = 0; n < 1000 && !found; n++) {
            av_assert0(av_read_frame(*ps, pkt) >= 0);
            if (pkt->stream_index == audio) {
                int64_t pts = av_rescale_q(pkt->pts, (*ps)->streams[audio]->time_base,
                                           AV_TIME_BASE_Q);
                av_log(NULL, AV_LOG_INFO, "reactivated target=%"PRId64" first=%"PRId64"\n",
                       target, pts);
                av_assert0(pts >= target - 100000 && pts <= target + 200000);
                found = 1;
            }
            av_packet_unref(pkt);
        }
        av_assert0(found);
    }
    puts("result=0");
    ret = 0;
end:
    av_packet_free(&pkt);
    return ret;
}

static int single_file_period_fallback_test(AVFormatContext **ps, const char *url)
{
    const int64_t targets[] = { 9000000, 2500000, 12000000 };
    const int64_t starts[] = { 4000000, 0, 4000000 };
    AVPacket *pkt = av_packet_alloc();
    int ret = avformat_open_input(ps, url, NULL, NULL);
    av_assert0(pkt);
    if (ret < 0)
        goto end;
    for (int i = 0; i < FF_ARRAY_ELEMS(targets); i++) {
        int64_t pts;
        av_assert0(avformat_seek_file(*ps, -1, INT64_MIN, targets[i], INT64_MAX, 0) >= 0);
        av_assert0(av_read_frame(*ps, pkt) >= 0);
        pts = av_rescale_q(pkt->pts, (*ps)->streams[pkt->stream_index]->time_base,
                           AV_TIME_BASE_Q);
        av_log(NULL, AV_LOG_INFO, "target=%"PRId64" first=%"PRId64"\n", targets[i], pts);
        av_assert0(pts >= starts[i] - 100000 && pts <= starts[i] + 100000);
        av_packet_unref(pkt);
    }
    puts("result=0");
    ret = 0;
end:
    av_packet_free(&pkt);
    return ret;
}

static int catalog_seek_test(AVFormatContext **ps, const char *url)
{
    AVFormatContext *s;
    AVPacket *pkt = av_packet_alloc();
    int saved_cs = -1, saved_pt = -1;
    const int64_t targets[] = { 3250000, 1250000, 4250000, 250000 };
    const char *selected_lang[] = { "pt", "cs", "cs", "en" };
    int ret = avformat_open_input(ps, url, NULL, NULL);
    av_assert0(pkt);
    if (ret < 0)
        goto end;
    s = *ps;
    for (int step = 0; step < FF_ARRAY_ELEMS(targets); step++) {
        int selected = -1, got = 0;
        av_assert0(avformat_seek_file(s, -1, INT64_MIN, targets[step], INT64_MAX, 0) >= 0);
        av_assert0(atoi(metadata_value(s->metadata, "dash_period_start")) == (targets[step] / 1000000) * 1000);
        for (int i = 0; i < s->nb_streams; i++) {
            AVStream *st = s->streams[i];
            const char *lang = metadata_value(st->metadata, "language");
            if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
                continue;
            st->discard = AVDISCARD_ALL;
            if (!strcmp(lang, selected_lang[step]) &&
                !strcmp(metadata_value(st->metadata, "dash_available"), "1") &&
                (strcmp(lang, "cs") || !strcmp(metadata_value(st->metadata, "variant_bitrate"), "192000")))
                selected = i;
        }
        av_assert0(selected >= 0);
        if (step == 0) saved_pt = selected;
        if (step == 1) saved_cs = selected;
        if (step == 2) av_assert0(selected == saved_cs);
        if (step > 0) {
            av_assert0(saved_pt >= 0);
            av_assert0(!strcmp(metadata_value(s->streams[saved_pt]->metadata, "dash_available"), "0"));
        }
        s->streams[selected]->discard = AVDISCARD_DEFAULT;
        for (int i = 0; i < 500 && !got; i++) {
            av_assert0(av_read_frame(s, pkt) >= 0);
            if (s->streams[pkt->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
                av_assert0(pkt->stream_index == selected);
                got = 1;
            }
            av_packet_unref(pkt);
        }
        av_assert0(got);
    }
    puts("result=0");
    ret = 0;
end:
    av_packet_free(&pkt);
    return ret;
}

static int catalog_empty_test(AVFormatContext **ps, const char *url)
{
    AVFormatContext *s;
    AVPacket *pkt = av_packet_alloc();
    int boundaries = 0, counts[3] = { 0 };
    int ret = avformat_open_input(ps, url, NULL, NULL);
    av_assert0(pkt);
    if (ret < 0)
        goto end;
    s = *ps;
    for (int i = 0; i < 1000; i++) {
        int period;
        ret = av_read_frame(s, pkt);
        period = atoi(metadata_value(s->metadata, "dash_period_start")) / 1000;
        if (ret == AVERROR(EAGAIN)) {
            const char *wanted = period == 1 ? "pt" : "en";
            int selected = -1;
            av_assert0(period == ++boundaries);
            for (int j = 0; j < s->nb_streams; j++) {
                AVStream *st = s->streams[j];
                st->discard = AVDISCARD_ALL;
                if (!strcmp(metadata_value(st->metadata, "language"), wanted) &&
                    !strcmp(metadata_value(st->metadata, "dash_available"), "1"))
                    selected = j;
            }
            av_assert0(selected >= 0);
            s->streams[selected]->discard = AVDISCARD_DEFAULT;
            continue;
        }
        if (ret < 0)
            break;
        av_assert0(period >= 0 && period < 3);
        av_assert0(!strcmp(metadata_value(s->streams[pkt->stream_index]->metadata, "language"),
                           period == 1 ? "pt" : "en"));
        counts[period]++;
        av_packet_unref(pkt);
    }
    av_assert0(ret == AVERROR_EOF && boundaries == 2);
    av_assert0(counts[0] && counts[1] && counts[2]);
    puts("result=0");
    ret = 0;
end:
    av_packet_free(&pkt);
    return ret;
}

static int catalog_return_test(AVFormatContext **ps, const char *url, int same_track)
{
    AVFormatContext *s;
    AVPacket *pkt = av_packet_alloc();
    int last = -1, counts[3] = { 0 };
    int64_t last_audio_pts = AV_NOPTS_VALUE;
    int ret = avformat_open_input(ps, url, NULL, NULL);
    av_assert0(pkt);
    if (ret < 0)
        goto end;
    s = *ps;
    if ((ret = avformat_find_stream_info(s, NULL)) < 0)
        goto end;
    while ((ret = av_read_frame(s, pkt)) >= 0) {
        int period = atoi(metadata_value(s->metadata, "dash_period_start")) / 1000;
        AVStream *st = s->streams[pkt->stream_index];
        av_assert0(period >= 0 && period < 3 && period >= last);
        if (period != last) {
            const char *wanted = !same_track && period == 1 ? "cs" : "en";
            int selected = -1;
            if (same_track && last == 1)
                av_assert0(last_audio_pts >= 2 * AV_TIME_BASE - 32000);
            for (int i = 0; i < s->nb_streams; i++) {
                AVStream *a = s->streams[i];
                if (a->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
                    continue;
                a->discard = AVDISCARD_ALL;
                if (!strcmp(metadata_value(a->metadata, "language"), wanted) &&
                    !strcmp(metadata_value(a->metadata, "dash_available"), "1"))
                    selected = i;
            }
            av_assert0(selected >= 0);
            s->streams[selected]->discard = AVDISCARD_DEFAULT;
            last = period;
            last_audio_pts = AV_NOPTS_VALUE;
        }
        if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO &&
            st->discard != AVDISCARD_ALL) {
            int64_t pts = av_rescale_q(pkt->pts, st->time_base, AV_TIME_BASE_Q);
            size_t side_size;
            const uint8_t *skip = av_packet_get_side_data(pkt, AV_PKT_DATA_SKIP_SAMPLES,
                                                           &side_size);
            av_assert0(pts >= (int64_t)period * AV_TIME_BASE - 100000);
            av_assert0(last_audio_pts == AV_NOPTS_VALUE || pts > last_audio_pts);
            if (!period && pts > 100000 && skip && side_size >= 10)
                av_assert0(!AV_RL32(skip));
            last_audio_pts = pts;
            counts[period]++;
        }
        av_packet_unref(pkt);
    }
    av_assert0(ret == AVERROR_EOF && counts[0] && counts[1] && counts[2]);
    puts("result=0");
    ret = 0;
end:
    av_packet_free(&pkt);
    return ret;
}

static int real_catalog_test(AVFormatContext **ps, const char *url)
{
    AVFormatContext *s;
    AVPacket *pkt = av_packet_alloc();
    int last = -1, en = -1, pt = -1, frames[5] = { 0 }, packets[5] = { 0 };
    int ret = avformat_open_input(ps, url, NULL, NULL);
    av_assert0(pkt);
    if (ret < 0)
        goto end;
    s = *ps;
    for (int n = 0; n < 10000 && (ret = av_read_frame(s, pkt)) >= 0; n++) {
        int period = atoi(metadata_value(s->metadata, "dash_period_start")) / 1920;
        AVStream *st = s->streams[pkt->stream_index];
        av_assert0(period >= 0 && period < 5 && period >= last);
        if (period != last) {
            int available_en = 0, cs = 0, sk = 0, available_pt = 0, selected = -1;
            av_assert0(period == last + 1);
            for (int i = 0; i < s->nb_streams; i++) {
                AVStream *a = s->streams[i];
                const char *lang = metadata_value(a->metadata, "language");
                int available = !strcmp(metadata_value(a->metadata, "dash_available"), "1");
                if (a->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
                    continue;
                if (!strcmp(lang, "en")) {
                    if (en < 0) en = i;
                    av_assert0(en == i);
                    available_en += available;
                } else if (!strcmp(lang, "cs")) cs += available;
                else if (!strcmp(lang, "sk")) sk += available;
                else if (!strcmp(lang, "pt")) { pt = i; available_pt += available; }
                a->discard = AVDISCARD_ALL;
            }
            av_assert0(available_en == (period != 3));
            av_assert0(cs == (period == 1 || period == 2 || period == 4));
            av_assert0(sk == (period == 1 || period == 2 || period == 4));
            av_assert0(available_pt == (period == 3));
            selected = period == 3 ? pt : en;
            av_assert0(selected >= 0);
            s->streams[selected]->discard = AVDISCARD_DEFAULT;
            printf("period=%d streams=%u\n", period, s->nb_streams);
            last = period;
        }
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            av_assert0(st->codecpar->codec_id ==
                       (period == 2 || period == 3 ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264));
            av_assert0(st->codecpar->width == (period == 0 || period == 4 ? 64 :
                                               period == 3 ? 128 : 96));
            frames[period]++;
        } else if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            av_assert0(st->codecpar->codec_id == AV_CODEC_ID_EAC3);
            packets[period]++;
        }
        av_packet_unref(pkt);
    }
    av_assert0(ret == AVERROR_EOF);
    for (int i = 0; i < 5; i++)
        av_assert0(frames[i] >= 40 && packets[i] >= 40);
    puts("result=0");
    ret = 0;
end:
    av_packet_free(&pkt);
    return ret;
}

static int switch_test(AVFormatContext **ps, const char *url)
{
    AVFormatContext *s;
    AVPacket *pkt = av_packet_alloc();
    AVDictionary *options = NULL;
    const int64_t targets[] = {0, 12375000, 4375000, 30375000, 32375000};
    int audio[2], video = -1, n_audio = 0, ret, stage, i;

    av_assert0(pkt);
    av_dict_set(&options, "dash_subtitle_default_discard", "1", 0);
    ret = avformat_open_input(ps, url, NULL, &options);
    av_dict_free(&options);
    if (ret < 0)
        goto end;
    s = *ps;
    for (i = 0; i < s->nb_streams; i++) {
        if (s->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && n_audio < 2)
            audio[n_audio++] = i;
        if (s->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
            video = i;
    }
    av_assert0(n_audio == 2 && video >= 0);
    s->streams[audio[1]]->discard = AVDISCARD_ALL;
    for (stage = 0; stage < FF_ARRAY_ELEMS(targets); stage++) {
        int selected = audio[stage & 1], seen[2] = {0};
        int64_t progress[2] = {INT64_MIN, INT64_MIN};
        if (stage) {
            /* The newly selected component is closed while this seek runs. */
            if (stage < 4) {
                ret = avformat_seek_file(s, -1, INT64_MIN, targets[stage], INT64_MAX, 0);
                if (ret < 0)
                    goto end;
            }
            s->streams[audio[!(stage & 1)]]->discard = AVDISCARD_ALL;
            s->streams[selected]->discard = AVDISCARD_DEFAULT;
        }
        for (i = 0; i < 3000; i++) {
            int kind;
            int64_t pts;
            ret = av_read_frame(s, pkt);
            if (ret < 0)
                goto end;
            av_assert0(pkt->stream_index == video || pkt->stream_index == selected);
            kind = pkt->stream_index == selected;
            pts = av_rescale_q(pkt->pts, s->streams[pkt->stream_index]->time_base,
                               AV_TIME_BASE_Q);
            if (!seen[kind]++)
                printf("stage=%d type=%d first_us=%"PRId64"\n", stage, kind, pts);
            progress[kind] = pts;
            av_packet_unref(pkt);
            if (progress[0] >= targets[stage] + 2000000 &&
                progress[1] >= targets[stage] + 2000000)
                break;
        }
        av_assert0(i < 3000);
    }
end:
    av_packet_free(&pkt);
    return ret;
}

static int codec_catalog_test(AVFormatContext **ps, const char *url)
{
    AVFormatContext *s;
    AVPacket *pkt = av_packet_alloc();
    int streams[2] = { -1, -1 }, seen[2][3] = { { 0 } }, ret;

    av_assert0(pkt);
    ret = avformat_open_input(ps, url, NULL, NULL);
    if (ret < 0)
        goto end;
    s = *ps;
    for (int i = 0; i < s->nb_streams; i++) {
        if (s->streams[i]->codecpar->codec_id == AV_CODEC_ID_AAC)
            streams[0] = i;
        if (s->streams[i]->codecpar->codec_id == AV_CODEC_ID_AC3)
            streams[1] = i;
    }
    av_assert0(streams[0] >= 0 && streams[1] >= 0 && streams[0] != streams[1]);
    while ((ret = av_read_frame(s, pkt)) >= 0) {
        int track = pkt->stream_index == streams[0] ? 0 :
                    pkt->stream_index == streams[1] ? 1 : -1;
        AVStream *st = s->streams[pkt->stream_index];
        int period = atoi(metadata_value(st->metadata, "dash_period_start")) / 1000;
        av_assert0(track >= 0 && period >= 0 && period < 3);
        av_assert0(st->codecpar->codec_id ==
                   (period == 2 ? AV_CODEC_ID_EAC3 :
                    track == 0 ? AV_CODEC_ID_AAC : AV_CODEC_ID_AC3));
        seen[track][period] = 1;
        av_packet_unref(pkt);
    }
    if (ret == AVERROR_EOF) {
        for (int track = 0; track < 2; track++)
            for (int period = 0; period < 3; period++)
                av_assert0(seen[track][period]);
        ret = 0;
    }
    if (ret >= 0) {
        const int64_t targets[] = { 1200000, 2200000, 200000 };
        for (int i = 0; i < FF_ARRAY_ELEMS(targets); i++) {
            int found[2] = { 0 }, period = targets[i] / AV_TIME_BASE;
            ret = avformat_seek_file(s, -1, INT64_MIN, targets[i], INT64_MAX, 0);
            if (ret < 0)
                goto end;
            for (int count = 0; count < 500 && (!found[0] || !found[1]); count++) {
                int track;
                AVStream *st;
                ret = av_read_frame(s, pkt);
                if (ret < 0)
                    goto end;
                track = pkt->stream_index == streams[0] ? 0 :
                        pkt->stream_index == streams[1] ? 1 : -1;
                av_assert0(track >= 0);
                st = s->streams[pkt->stream_index];
                av_assert0(atoi(metadata_value(st->metadata, "dash_period_start")) == period * 1000);
                av_assert0(st->codecpar->codec_id ==
                           (period == 2 ? AV_CODEC_ID_EAC3 :
                            track == 0 ? AV_CODEC_ID_AAC : AV_CODEC_ID_AC3));
                found[track] = 1;
                av_packet_unref(pkt);
            }
            av_assert0(found[0] && found[1]);
        }
    }
end:
    av_packet_free(&pkt);
    return ret;
}

static int frame_rate_test(AVFormatContext **ps, const char *url)
{
    AVFormatContext *s = *ps;
    AVPacket *pkt = av_packet_alloc();
    int video = -1, ret;

    av_assert0(pkt);
    s->max_analyze_duration = AV_TIME_BASE;
    ret = avformat_open_input(ps, url, NULL, NULL);
    if (ret < 0)
        goto end;
    s = *ps;
    ret = avformat_find_stream_info(s, NULL);
    if (ret < 0)
        goto end;
    for (int i = 0; i < s->nb_streams; i++)
        if (s->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
            video = i;
    av_assert0(video >= 0);
    fprintf(stderr, "probe avg=%d/%d", s->streams[video]->avg_frame_rate.num,
           s->streams[video]->avg_frame_rate.den);
#if FF_API_R_FRAME_RATE
    fprintf(stderr, " r=%d/%d", s->streams[video]->r_frame_rate.num,
           s->streams[video]->r_frame_rate.den);
#endif
    fputc('\n', stderr);
    for (int i = 0; i < 30; i++) {
        AVStream *st = s->streams[video];
        AVRational rate = st->avg_frame_rate;
#if FF_API_R_FRAME_RATE
        if (!rate.num || !rate.den)
            rate = st->r_frame_rate;
#endif
        av_assert0(!av_cmp_q(rate, (AVRational){ 25, 1 }));
        ret = av_read_frame(s, pkt);
        if (ret < 0)
            goto end;
        av_packet_unref(pkt);
    }
    ret = 0;
end:
    av_packet_free(&pkt);
    return ret;
}

int main(int argc, char **argv)
{
    AVFormatContext *s = avformat_alloc_context();
    int ret;
    av_assert0(s && argc >= 3);
    s->interrupt_callback.callback = interrupted;
    if (!strcmp(argv[1], "mixed-codec-refresh")) {
        deadline = av_gettime_relative() + 15000000;
        ret = mixed_codec_refresh_test(&s, argv[2]);
        avformat_close_input(&s);
        printf("result=%d\n", ret);
        return ret < 0;
    } else if (!strcmp(argv[1], "frame-rate")) {
        deadline = av_gettime_relative() + 15000000;
        ret = frame_rate_test(&s, argv[2]);
        avformat_close_input(&s);
        printf("result=%d\n", ret);
        return ret < 0;
    } else if (!strcmp(argv[1], "codec-catalog")) {
        deadline = av_gettime_relative() + 15000000;
        ret = codec_catalog_test(&s, argv[2]);
        avformat_close_input(&s);
        printf("result=%d\n", ret);
        return ret < 0;
    } else if (!strcmp(argv[1], "real-catalog")) {
        deadline = av_gettime_relative() + 15000000;
        ret = real_catalog_test(&s, argv[2]);
        avformat_close_input(&s);
        return ret < 0;
    } else if (!strcmp(argv[1], "catalog-empty")) {
        deadline = av_gettime_relative() + 15000000;
        ret = catalog_empty_test(&s, argv[2]);
    } else if (!strcmp(argv[1], "catalog-return") ||
               !strcmp(argv[1], "catalog-same")) {
        ret = catalog_return_test(&s, argv[2], !strcmp(argv[1], "catalog-same"));
        avformat_close_input(&s);
        return ret < 0;
    } else if (!strcmp(argv[1], "catalog-seek")) {
        deadline = av_gettime_relative() + 15000000;
        ret = catalog_seek_test(&s, argv[2]);
        avformat_close_input(&s);
        return ret < 0;
    } else if (!strcmp(argv[1], "single-file-period-seek")) {
        deadline = av_gettime_relative() + 15000000;
        ret = single_file_period_seek_test(&s, argv[2]);
        avformat_close_input(&s);
        return ret < 0;
    } else if (!strcmp(argv[1], "single-file-period-fallback")) {
        deadline = av_gettime_relative() + 15000000;
        ret = single_file_period_fallback_test(&s, argv[2]);
        avformat_close_input(&s);
        return ret < 0;
    } else if (!strcmp(argv[1], "ad-break")) {
        deadline = av_gettime_relative() + 15000000;
        ret = ad_break_test(&s, argv[2]);
        avformat_close_input(&s);
        return ret < 0;
    } else if (!strcmp(argv[1], "catalog-refresh")) {
        deadline = av_gettime_relative() + 15000000;
        ret = catalog_refresh_test(&s, argv[2]);
        avformat_close_input(&s);
        return ret < 0;
    } else if (!strcmp(argv[1], "catalog")) {
        deadline = av_gettime_relative() + 15000000;
        ret = catalog_test(&s, argv[2]);
        avformat_close_input(&s);
        return ret < 0;
    } else if (!strcmp(argv[1], "parameters")) {
        ret = parameters_test();
        match_test();
        codec_match_test();
        avformat_free_context(s);
        printf("result=%d\n", ret);
        return ret < 0;
    } else if (!strcmp(argv[1], "probe-config") || !strcmp(argv[1], "probe-seek")) {
        AVPacket *pkt = av_packet_alloc();
        DASHContext *c;
        int saw_initial = 0, saw_next = 0;
        av_assert0(pkt);
        deadline = av_gettime_relative() + 15000000;
        av_assert0(avformat_open_input(&s, argv[2], NULL, NULL) >= 0);
        c = s->priv_data;
        ffformatcontext(s)->missing_streams = 1;
        s->probesize = 20 * 1024 * 1024;
        s->max_analyze_duration = 10 * AV_TIME_BASE;
        av_assert0(avformat_find_stream_info(s, NULL) >= 0);
        ffformatcontext(s)->missing_streams = 0;
        av_assert0(c->pending_rep);
        if (!strcmp(argv[1], "probe-seek")) {
            AVStream *st;
            const AVDictionaryEntry *period;
            av_assert0(avformat_seek_file(s, -1, INT64_MIN, 2250000, INT64_MAX, 0) >= 0);
            av_assert0(!c->pending_rep);
            av_assert0(av_read_frame(s, pkt) >= 0);
            st = s->streams[pkt->stream_index];
            period = av_dict_get(st->metadata, "dash_period_start", NULL, 0);
            av_assert0(period && !strcmp(period->value, "2000"));
            av_assert0(st->codecpar->codec_id == AV_CODEC_ID_EAC3);
            av_packet_free(&pkt);
            avformat_close_input(&s);
            puts("result=0");
            return 0;
        }
        for (int i = 0; i < 500 && !saw_next; i++) {
            AVStream *st;
            const AVDictionaryEntry *period;
            av_assert0(av_read_frame(s, pkt) >= 0);
            st = s->streams[pkt->stream_index];
            period = av_dict_get(st->metadata, "dash_period_start", NULL, 0);
            av_assert0(period);
            if (!strcmp(period->value, "0")) {
                av_assert0(st->codecpar->codec_id == AV_CODEC_ID_AAC);
                saw_initial = 1;
            } else {
                av_assert0(!strcmp(period->value, "1000"));
                av_assert0(st->codecpar->codec_id == AV_CODEC_ID_AC3);
                saw_next = 1;
            }
            av_packet_unref(pkt);
        }
        av_assert0(saw_initial && saw_next);
        av_packet_free(&pkt);
        avformat_close_input(&s);
        puts("result=0");
        return 0;
    } else if (!strcmp(argv[1], "seek-missing")) {
        AVPacket *pkt = av_packet_alloc();
        DASHContext *c;
        int audio = -1, seen = 0;
        av_assert0(pkt);
        deadline = av_gettime_relative() + 15000000;
        av_assert0(avformat_open_input(&s, argv[2], NULL, NULL) >= 0);
        c = s->priv_data;
        av_assert0(c->n_audios == 1);
        audio = c->audios[0]->assoc_stream[0]->index;
        av_assert0(avformat_seek_file(s, -1, INT64_MIN, 1250000, INT64_MAX, 0) >= 0);
        av_assert0(c->audios[0]->unavailable && !c->audios[0]->ctx);
        for (int i = 0; i < 5; i++) {
            av_assert0(av_read_frame(s, pkt) >= 0 && pkt->stream_index != audio);
            av_packet_unref(pkt);
        }
        av_assert0(avformat_seek_file(s, -1, INT64_MIN, 2250000, INT64_MAX, 0) >= 0);
        av_assert0(!c->audios[0]->unavailable);
        for (int i = 0; i < 200 && !seen; i++) {
            av_assert0(av_read_frame(s, pkt) >= 0);
            seen = pkt->stream_index == audio;
            av_packet_unref(pkt);
        }
        av_assert0(seen);
        av_packet_free(&pkt);
        avformat_close_input(&s);
        puts("result=0");
        return 0;
    } else if (!strcmp(argv[1], "config")) {
        AVPacket *pkt = av_packet_alloc();
        int count = 0;
        av_assert0(pkt);
        deadline = av_gettime_relative() + 15000000;
        ret = avformat_open_input(&s, argv[2], NULL, NULL);
        while (ret >= 0 && (ret = av_read_frame(s, pkt)) >= 0) {
            AVStream *st = s->streams[pkt->stream_index];
            const AVDictionaryEntry *generation =
                av_dict_get(st->metadata, "dash_generation", NULL, 0);
            const AVDictionaryEntry *period =
                av_dict_get(st->metadata, "dash_period_start", NULL, 0);
            const AVDictionaryEntry *id = av_dict_get(st->metadata, "id", NULL, 0);
            const AVDictionaryEntry *role = av_dict_get(st->metadata, "role", NULL, 0);
            printf("codec=%s generation=%s rate=%d channels=%d period=%s id=%s role=%s default=%d\n",
                   avcodec_get_name(st->codecpar->codec_id),
                   generation ? generation->value : "-",
                   st->codecpar->sample_rate, st->codecpar->ch_layout.nb_channels,
                   period ? period->value : "-", id ? id->value : "-",
                   role ? role->value : "-", !!(st->disposition & AV_DISPOSITION_DEFAULT));
            count++;
            av_packet_unref(pkt);
        }
        av_packet_free(&pkt);
        avformat_close_input(&s);
        return ret != AVERROR_EOF || !count;
    } else if (!strcmp(argv[1], "switch")) {
        deadline = av_gettime_relative() + 15000000;
        ret = switch_test(&s, argv[2]);
        printf("result=%d\n", ret);
        avformat_close_input(&s);
        return ret < 0;
    } else if (!strcmp(argv[1], "fragment")) {
        char extensions[] = "ALL";
        DASHContext c = {.allowed_extensions = extensions,
            .max_url_size = MAX_URL_SIZE, .interrupt_callback = &s->interrupt_callback};
        struct fragment fragment = {.url = argv[2], .size = -1};
        struct representation rep = {.parent = s, .cur_seg = &fragment};
        int64_t start = av_gettime_relative();
        av_assert0(argc == 5);
        c.is_live = atoi(argv[3]);
        if (atoi(argv[4]))
            deadline = start + atoi(argv[4]) * 1000;
        s->priv_data = &c;
        s->url = av_strdup(argv[2]);
        av_assert0(s->url);
        ret = open_media_fragment(&c, &rep);
        printf("result=%d elapsed=%"PRId64"\n", ret, av_gettime_relative() - start);
        ff_format_io_close(s, &rep.input);
        forget_redirect(&c);
        s->priv_data = NULL;
        avformat_free_context(s);
        return 0;
    } else {
        AVDictionary *options = NULL;
        AVPacket *packet = av_packet_alloc();
        int count = 0;
        av_assert0(packet);
        deadline = av_gettime_relative() + 10000000;
        av_dict_set(&options, "dash_subtitle_default_discard", "1", 0);
        ret = avformat_open_input(&s, argv[2], NULL, &options);
        av_dict_free(&options);
        if (ret >= 0) {
            while (count < 400 && (ret = av_read_frame(s, packet)) >= 0) {
                AVStream *stream = s->streams[packet->stream_index];
                printf("packet=%d type=%d pts=%"PRId64" dts=%"PRId64"\n",
                       packet->stream_index, stream->codecpar->codec_type,
                       packet->pts, packet->dts);
                count++;
                av_packet_unref(packet);
            }
        }
        printf("result=%d packets=%d\n", ret, count);
        av_packet_free(&packet);
        avformat_close_input(&s);
        return count ? 0 : 1;
    }
}
