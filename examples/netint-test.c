#include <upipe/ubase.h>
#include <upipe/upump.h>
#include <upipe/upipe.h>
#include <upipe/umem_alloc.h>
#include <upipe/udict_inline.h>
#include <upipe/uref_dump.h>
#include <upipe/uref_std.h>
#include <upipe/uref_clock.h>
#include <upipe/uref_void_flow.h>
#include <upipe/uref_block_flow.h>
#include <upipe/uref_block.h>
#include <upipe/uref_pic_flow_formats.h>
#include <upipe/uref_pic_flow.h>
#include <upipe/uref_pic.h>
#include <upipe/uclock_std.h>
#include <upipe/uprobe.h>
#include <upipe/uprobe_prefix.h>
#include <upipe/uprobe_stdio.h>
#include <upipe/uprobe_uref_mgr.h>
#include <upipe/uprobe_uclock.h>
#include <upipe/uprobe_upump_mgr.h>
#include <upipe/uprobe_ubuf_mem.h>
#include <upipe/umutex.h>
#include <upump-ev/upump_ev.h>
#include <upipe-modules/upipe_void_source.h>
#include <upipe-modules/upipe_video_blank.h>
#include <upipe-modules/upipe_setflowdef.h>
#include <upipe-modules/upipe_probe_uref.h>
#include <upipe-modules/upipe_worker_source.h>
#include <upipe-modules/upipe_worker_linear.h>
#include <upipe-modules/upipe_worker_sink.h>
#include <upipe-modules/upipe_null.h>
#include <upipe-pthread/umutex_pthread.h>
#include <upipe-pthread/uprobe_pthread_upump_mgr.h>
#include <upipe-pthread/upipe_pthread_transfer.h>
#include <upipe-filters/uref_opus_flow.h>
#include <upipe-filters/upipe_filter_format.h>
#include <upipe-filters/upipe_filter_encode.h>
#include <upipe-swscale/upipe_sws.h>
#include <upipe-swresample/upipe_swr.h>
#include <upipe-av/upipe_av.h>
#include <upipe-av/upipe_avcodec_encode.h>
#include <upipe-av/upipe_avfilter.h>
#include <upipe-x264/upipe_x264.h>
#include <upipe-x265/upipe_x265.h>

#include <libswscale/swscale.h>
#include <libavfilter/buffersrc.h>
#include <libavfilter/buffersink.h>
#include <libavcodec/avcodec.h>
#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <unistd.h>
#include <getopt.h>

enum common_type {
    COMMON_TYPE_SOURCE,
    COMMON_TYPE_ENCODER,
    COMMON_TYPE_SINK,
};

struct common {
    enum common_type type;
    char *name;
    struct uchain uchain;
    struct uprobe *uprobe;
    struct upipe *upipe;
};

UBASE_FROM_TO(common, uchain, uchain, uchain);

struct source {
    struct common common;
    const struct uref_pic_flow_format *format;
    unsigned width;
    unsigned height;
    struct urational fps;
    bool progressive;
    bool overscan;
    bool hwupload;
};

UBASE_FROM_TO(source, common, common, common)
UBASE_FROM_TO(source, uchain, uchain, common.uchain);

struct sink {
    struct common common;
};

UBASE_FROM_TO(sink, common, common, common);
UBASE_FROM_TO(sink, uchain, uchain, common.uchain);

struct encoder {
    struct common common;
    const struct uref_pic_flow_format *format;
    const char *codec;
    const char *hw_type;
    const char *hw_device;
    const char *bitrate;
    const char *profile;
    const char *preset;
    const char *tune;
    unsigned width;
    unsigned height;
    struct urational fps;
    bool deinterlace;
    bool overscan;
    int bit_depth;
    struct udict *options;
};

UBASE_FROM_TO(encoder, common, common, common);
UBASE_FROM_TO(encoder, uchain, uchain, common.uchain);

#define UDICT_POOL_DEPTH        0
#define UREF_POOL_DEPTH         0
#define UBUF_POOL_DEPTH         0
#define UBUF_SHARED_POOL_DEPTH  0
#define UPUMP_POOL              0
#define UPUMP_BLOCKER_POOL      0
#define XFER_POOL               0
#define SWS_FLAGS               (SWS_FULL_CHR_H_INP | SWS_BICUBIC)
#define SC_LATENCY              (UCLOCK_FREQ)
#define ENC_IN_QUEUE_LENGTH     255
#define ENC_OUT_QUEUE_LENGTH    255
#define VIDEO_LATENCY           (UCLOCK_FREQ / 3)
#define XFER_QUEUE              255

static struct uclock *uclock = NULL;
static struct udict_mgr *udict_mgr = NULL;
static struct uref_mgr *uref_mgr = NULL;
static struct uprobe *uprobe_main = NULL;
static enum uprobe_log_level uprobe_log_level = UPROBE_LOG_INFO;
static struct uchain items = { &items, &items };

static unsigned change_count = 0;
static unsigned current_count = 0;

static const char *codec_name = "h264_ni_quadra_enc";
static const char *hw_type = "ni_quadra";
static const char *hw_device = NULL;
static bool sched_rr = false;
static bool threaded = false;

static unsigned fmt_queue_in = 1;
static unsigned fmt_queue_out = 1;
static unsigned enc_queue_in = 1;
static unsigned enc_queue_out = 1;

UREF_ATTR_UNSIGNED(netint_test, property, "netint.p", test property);

/*
 * utility
 */

static int udict_option_add(struct udict *udict, const char *key,
                            const char *value)
{
    return udict_set_string(udict, value, UDICT_TYPE_STRING, key);
}

static inline struct upipe_mgr *xfer_alloc(const char *format, ...)
{
    pthread_attr_t attr;
    struct sched_param param;
    int prio = 0;
    int priority = INT_MAX;
    va_list args;

    va_start(args, format);
    int ret = vsnprintf(NULL, 0, format, args);
    va_end(args);
    assert(ret > 0);

    char name[ret + 1];
    va_start(args, format);
    vsnprintf(name, ret + 1, format, args);
    va_end(args);

    pthread_attr_init(&attr);
    pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    if (priority != INT_MAX && sched_rr) {
        pthread_attr_setschedpolicy(&attr, SCHED_RR);
        param.sched_priority = priority;
    } else {
        pthread_attr_setschedpolicy(&attr, SCHED_OTHER);
        param.sched_priority = 0;
        prio = priority;
    }
    pthread_attr_setschedparam(&attr, &param);
    struct umutex *mutex = umutex_pthread_alloc(0);
    assert(mutex);
    struct upipe_mgr *xfer_mgr = upipe_pthread_xfer_mgr_alloc_prio_named(
        XFER_QUEUE, XFER_POOL,
        uprobe_use(uprobe_main),
        upump_ev_mgr_alloc_loop,
        UPUMP_POOL, UPUMP_BLOCKER_POOL,
        mutex, NULL, &attr, prio,
        name);
    umutex_release(mutex);
    assert(xfer_mgr);
    return xfer_mgr;
}

/*
 * source, sink, decoder, encoder...
 */

static struct common *common_next(struct common *common)
{
    struct uchain *uchain = common ? common_to_uchain(common) : NULL;

    if (uchain && ulist_is_last(&items, uchain))
        return NULL;
    else if (uchain)
        return common_from_uchain(uchain->next);
    else if (ulist_empty(&items))
        return NULL;
    else
        return common_from_uchain(ulist_peek(&items));
}

#define common_foreach(Name)                                    \
    for (struct common *Name = common_next(NULL); Name != NULL; \
         Name = common_next(Name))

static struct common *common_pop(void)
{
    struct uchain *uchain = ulist_pop(&items);
    return uchain ? common_from_uchain(uchain) : NULL;
}

#define COMMON_DEFINE_CAST(Name, Type)                          \
static inline struct Name *common_##Name(struct common *common) \
{                                                               \
    return common && common->type == COMMON_TYPE_##Type         \
             ? Name##_from_common(common)                       \
             : NULL;                                            \
}

COMMON_DEFINE_CAST(source, SOURCE);
COMMON_DEFINE_CAST(sink, SINK);
COMMON_DEFINE_CAST(encoder, ENCODER);

static void common_open(struct common *common)
{
    assert(common);
    common->uprobe = uprobe_pfx_alloc(uprobe_use(uprobe_main), uprobe_log_level,
                                      common->name);
    assert(common->uprobe);
    uprobe_notice(common->uprobe, NULL, "open");
}

static void common_close(struct common *common)
{
    assert(common);
    if (common->uprobe)
        uprobe_notice(common->uprobe, NULL, "close");
    struct upipe *upipe = common->upipe;
    struct uprobe *uprobe = common->uprobe;
    common->upipe = NULL;
    common->uprobe = NULL;
    upipe_release(upipe);
    uprobe_release(uprobe);
}

static void common_init(struct common *common, enum common_type type,
                        const char *name)
{
    assert(common);
    common->type = type;
    common->name = strdup(name);
    assert(name);
    common->uprobe = NULL;
    common->upipe = NULL;
    ulist_add(&items, common_to_uchain(common));
}

static void common_clean(struct common *common)
{
    assert(common);
    common_close(common);
    if (common->uchain.next)
        ulist_delete(common_to_uchain(common));
    free(common->name);
}

/*
 * source
 */

static int catch_source(struct uprobe *uprobe, struct upipe *upipe, int event,
                        va_list args)
{
    struct uref *uref = NULL;
    struct upump **upump_p = NULL;
    bool *drop_p = NULL;

    if (uprobe_probe_uref_check(event, args, &uref, &upump_p, &drop_p)) {
        common_foreach(common) {
            struct encoder *encoder = common_encoder(common);
            if (encoder) {
                struct uref *uref_tmp = uref_dup(uref);
                upipe_input(encoder->common.upipe, uref_tmp, NULL);
            }
        }

        if (!change_count || !current_count++)
            return UBASE_ERR_NONE;
        if (current_count % change_count)
            return UBASE_ERR_NONE;

        upipe_info(upipe, "change output");
        struct uref *flow_def = NULL;
        upipe_get_flow_def(upipe, &flow_def);
        assert(flow_def);
        flow_def = uref_dup(flow_def);

        uref_netint_test_set_property(flow_def, current_count);

        common_foreach(common) {
            struct encoder *encoder = common_encoder(common);
            if (encoder)
                upipe_set_flow_def(encoder->common.upipe, flow_def);
        }

        uref_free(flow_def);

        return UBASE_ERR_NONE;
    } else if (event == UPROBE_NEW_FLOW_DEF) {
        struct uref *flow_def = va_arg(args, struct uref *);

        common_foreach(common) {
            struct encoder *encoder = common_encoder(common);
            if (encoder)
                upipe_set_flow_def(encoder->common.upipe, flow_def);
        }
    }
    return uprobe_throw_next(uprobe, upipe, event, args);
}

static struct upipe *source_build(struct source *config)
{
    assert(config);

    struct uref *flow_def_source = uref_void_flow_alloc_def(uref_mgr);
    assert(flow_def_source);
    uref_clock_set_duration(flow_def_source,
                            config->fps.den * UCLOCK_FREQ / config->fps.num);

    struct uref *flow_def_video =
        uref_pic_flow_alloc_format(uref_mgr, config->format);
    assert(flow_def_video);
    uref_pic_flow_set_vsize(flow_def_video, config->height);
    uref_pic_flow_set_hsize(flow_def_video, config->width);
    uref_pic_flow_set_fps(flow_def_video, config->fps);
    uref_pic_set_progressive(flow_def_video, config->progressive);
    uref_pic_flow_set_overscan(flow_def_video, config->overscan);

    uprobe_throw(config->common.uprobe, NULL, UPROBE_FREEZE_UPUMP_MGR);

    struct upipe_mgr *upipe_voidsrc_mgr = upipe_voidsrc_mgr_alloc();
    struct upipe *source =
        upipe_flow_alloc(upipe_voidsrc_mgr,
                         uprobe_pfx_alloc(uprobe_use(config->common.uprobe),
                                          UPROBE_LOG_VERBOSE, "void"),
                         flow_def_source);
    upipe_mgr_release(upipe_voidsrc_mgr);
    assert(source);

    struct upipe_mgr *upipe_vblk_mgr = upipe_vblk_mgr_alloc();
    struct upipe *vblk =
        upipe_flow_alloc(upipe_vblk_mgr,
                         uprobe_pfx_alloc(uprobe_use(config->common.uprobe),
                                          UPROBE_LOG_VERBOSE, "source"),
                         flow_def_video);
    upipe_mgr_release(upipe_vblk_mgr);
    assert(vblk);

    struct upipe *avfilt = NULL;
    if (config->hwupload) {
        struct upipe_mgr *upipe_avfilt_mgr = upipe_avfilt_mgr_alloc();
        struct upipe *avfilt =
            upipe_void_alloc(upipe_avfilt_mgr,
                             uprobe_pfx_alloc(uprobe_use(config->common.uprobe),
                                              UPROBE_LOG_VERBOSE, "hwupload"));
        upipe_mgr_release(upipe_avfilt_mgr);
        assert(avfilt);
        upipe_avfilt_set_hw_config(avfilt, "ni_quadra", hw_device);
        upipe_avfilt_set_filters_desc(avfilt, "hwupload");
    }

    struct upipe_mgr *upipe_probe_uref_mgr = upipe_probe_uref_mgr_alloc();
    struct upipe *probe_uref = upipe_void_alloc(
        upipe_probe_uref_mgr,
        uprobe_pfx_alloc(
            uprobe_alloc(catch_source, uprobe_use(config->common.uprobe)),
            UPROBE_LOG_VERBOSE, "probe"));
    upipe_mgr_release(upipe_probe_uref_mgr);
    assert(probe_uref);

    struct upipe_mgr *upipe_null_mgr = upipe_null_mgr_alloc();
    struct upipe *null = upipe_void_alloc(
        upipe_null_mgr, uprobe_pfx_alloc(uprobe_use(config->common.uprobe),
                                         UPROBE_LOG_VERBOSE, "null"));
    upipe_mgr_release(upipe_null_mgr);
    assert(null);

    upipe_set_output(source, vblk);
    if (avfilt) {
        upipe_set_output(vblk, avfilt);
        upipe_set_output(avfilt, probe_uref);
    }
    else
        upipe_set_output(vblk, probe_uref);
    upipe_set_output(probe_uref, null);
    upipe_release(vblk);
    upipe_release(null);
    upipe_release(avfilt);
    upipe_release(probe_uref);

    uprobe_throw(config->common.uprobe, NULL, UPROBE_THAW_UPUMP_MGR);

    uref_free(flow_def_video);
    uref_free(flow_def_source);

    return source;
}

static void source_open(struct source *source)
{
    if (source) {
        common_open(&source->common);
        source->common.upipe = source_build(source);
        assert(source->common.upipe);
    }
}

static struct source *source_new(const char *name)
{
    assert(name);

    struct source *source = calloc(1, sizeof (*source));
    assert(source);
    common_init(&source->common, COMMON_TYPE_SOURCE, name);
    return source;
}

static void source_del(struct source *source)
{
    if (source) {
        common_clean(&source->common);
        free(source);
    }
}

/*
 * encoder
 */

static struct upipe *encoder_build_ffmt(struct encoder *config)
{
    assert(config);
    struct uref *flow_def_filter =
        uref_pic_flow_alloc_format(uref_mgr, config->format);
    uref_pic_flow_set_vsize(flow_def_filter, config->height);
    uref_pic_flow_set_hsize(flow_def_filter, config->width);
    uref_pic_flow_set_fps(flow_def_filter, config->fps);
    uref_pic_set_progressive(flow_def_filter, config->deinterlace);
    uref_pic_flow_set_overscan(flow_def_filter, config->overscan);

    struct upipe_mgr *avfilt_mgr = upipe_avfilt_mgr_alloc();

    uprobe_throw(config->common.uprobe, NULL, UPROBE_FREEZE_UPUMP_MGR);

#if 1
    struct upipe_mgr *ffmt_mgr = upipe_ffmt_mgr_alloc();
    struct upipe_mgr *sws_mgr = upipe_sws_mgr_alloc();
    upipe_ffmt_mgr_set_sws_mgr(ffmt_mgr, sws_mgr);
    upipe_mgr_release(sws_mgr);
    struct upipe_mgr *swr_mgr = upipe_swr_mgr_alloc();
    upipe_ffmt_mgr_set_swr_mgr(ffmt_mgr, swr_mgr);
    upipe_mgr_release(swr_mgr);
    upipe_ffmt_mgr_set_avfilter_mgr(ffmt_mgr, avfilt_mgr);
    struct upipe *upipe =
        upipe_flow_alloc(ffmt_mgr,
                         uprobe_pfx_alloc(uprobe_use(config->common.uprobe),
                                          UPROBE_LOG_VERBOSE, "ffmt"),
                         flow_def_filter);
    assert(upipe);
    upipe_sws_set_flags(upipe, SWS_FLAGS);
    upipe_avfilt_set_hw_config(upipe, config->hw_type,
                               config->hw_device);
    //upipe_set_option(upipe, "threads", "1");
    //upipe_set_option(upipe, "ni_quadra_scale/filterblit", "0");
    upipe_mgr_release(ffmt_mgr);
#else
    struct upipe *upipe = upipe_void_alloc(
        avfilt_mgr,
        uprobe_pfx_alloc_va(uprobe_use(uprobe_main), UPROBE_LOG_VERBOSE,
                            "avfilt %li", config->id));
    upipe_avfilt_set_hw_config(upipe, config->hw_type,
                               config->hw_device);
    upipe_avfilt_set_filters_desc(upipe, "hwupload,ni_quadra_scale=size=1280x720:filterblit=0");
    upipe_set_option(upipe, "threads", "1");
#endif

    uprobe_throw(config->common.uprobe, NULL, UPROBE_THAW_UPUMP_MGR);

    if (threaded) {
        struct upipe_mgr *xfer = xfer_alloc("fmt.%s", config->common.name);
        assert(xfer);
        struct upipe_mgr *wlin = upipe_wlin_mgr_alloc(xfer);
        assert(wlin);
        upipe =
            upipe_wlin_alloc(wlin,
                             uprobe_pfx_alloc(uprobe_use(config->common.uprobe),
                                              UPROBE_LOG_VERBOSE, "wfmt"),
                             upipe,
                             uprobe_pfx_alloc(uprobe_use(config->common.uprobe),
                                              UPROBE_LOG_VERBOSE, "wfmt_x"),
                             fmt_queue_in, fmt_queue_out);
        upipe_mgr_release(wlin);
        upipe_mgr_release(xfer);
    }

    upipe_mgr_release(avfilt_mgr);
    uref_free(flow_def_filter);

    return upipe;
}

static struct upipe *encoder_build_encoder(struct encoder *config)
{
    struct udict *options = NULL;
    if (!config->options)
        options = udict_alloc(udict_mgr, 0);
    else
        options = udict_dup(config->options);

    if (config->bitrate)
        udict_option_add(options, "b", config->bitrate);
    if (config->profile)
        udict_option_add(options, "profile", config->profile);
    if (config->preset)
        udict_option_add(options, "preset", config->preset);
    if (config->tune)
        udict_option_add(options, "tune", config->tune);

    struct uref *flow_def_enc = uref_block_flow_alloc_def(uref_mgr, NULL);
    if (!strcmp(config->codec, "x264"))
        uref_flow_set_def(flow_def_enc, "block.h264.");
    else if (!strcmp(config->codec, "x262"))
        uref_flow_set_def(flow_def_enc, "block.mpeg2video.");
    else if (!strcmp(config->codec, "x265"))
        uref_flow_set_def(flow_def_enc, "block.hevc.");
    else if (!strcmp(config->codec, "libopus")) {
        uref_flow_set_def(flow_def_enc, "block.opus.");
        uref_opus_flow_set_encaps(flow_def_enc, UREF_OPUS_ENCAPS_TS);
        uref_avcenc_set_codec_name(flow_def_enc, config->codec);
    }
    else
        uref_avcenc_set_codec_name(flow_def_enc, config->codec);

    struct upipe_mgr *avcenc_mgr = upipe_avcenc_mgr_alloc();

    uprobe_throw(config->common.uprobe, NULL, UPROBE_FREEZE_UPUMP_MGR);

#if 1
    struct upipe_mgr *fenc_mgr = upipe_fenc_mgr_alloc();
    upipe_fenc_mgr_set_avcenc_mgr(fenc_mgr, avcenc_mgr);
    struct upipe *upipe =
        upipe_flow_alloc(fenc_mgr,
                         uprobe_pfx_alloc(uprobe_use(config->common.uprobe),
                                          UPROBE_LOG_VERBOSE, "enc"),
                         flow_def_enc);
    assert(upipe);
    upipe_mgr_release(fenc_mgr);
#else
    struct upipe *upipe = upipe_flow_alloc(
        avcenc_mgr,
        uprobe_pfx_alloc_va(uprobe_use(uprobe_main), UPROBE_LOG_VERBOSE,
                            "fenc %li", config->id),
        flow_def_enc);
    assert(upipe);
#endif

    /* avcenc configuration */
    upipe_set_option(upipe, "threads", "1");
    upipe_avcenc_set_slice_type_enforce(upipe, true);

    /* codec options */
    const char *key = NULL;
    enum udict_type type = UDICT_TYPE_END;
    while (ubase_check(udict_iterate(options, &key, &type)) &&
           type != UDICT_TYPE_END) {
        const char *value;
        if (key == NULL ||
            !ubase_check(udict_get_string(options, &value, type, key)))
            continue;
        upipe_dbg_va(upipe, "%s option: %s=%s", config->codec, key, value);
        if (!ubase_check(upipe_set_option(upipe, key, value)))
            upipe_warn_va(upipe, "option %s unknown", key);
    }

    uprobe_throw(config->common.uprobe, NULL, UPROBE_THAW_UPUMP_MGR);

    if (threaded) {
        struct upipe_mgr *xfer = xfer_alloc("enc.%s", config->common.name);
        assert(xfer);
        struct upipe_mgr *wlin = upipe_wlin_mgr_alloc(xfer);
        assert(wlin);
        upipe =
            upipe_wlin_alloc(wlin,
                             uprobe_pfx_alloc(uprobe_use(config->common.uprobe),
                                              UPROBE_LOG_VERBOSE, "wenc"),
                             upipe,
                             uprobe_pfx_alloc(uprobe_use(config->common.uprobe),
                                              UPROBE_LOG_VERBOSE, "wenc_x"),
                             enc_queue_in, enc_queue_out);
        upipe_mgr_release(wlin);
        upipe_mgr_release(xfer);
    }

    upipe_mgr_release(avcenc_mgr);
    uref_free(flow_def_enc);
    udict_free(options);

    return upipe;
}

static int catch_encoder(struct uprobe *uprobe, struct upipe *upipe, int event,
                         va_list args)
{
    struct uref *uref = NULL;
    struct upump **upump_p = NULL;
    bool *drop_p = NULL;

    if (uprobe_probe_uref_check(event, args, &uref, &upump_p, &drop_p)) {
        uint64_t pts = UINT64_MAX;
        uref_clock_get_pts_prog(uref, &pts);
        uint64_t now = uclock_now(uclock);
        if (pts < now) {
            uint64_t late = now - pts;
            static uint64_t last_late = 0;
            if (late > last_late) {
                upipe_warn_va(upipe, "get uref -%.2f ms",
                              late * 1000. / UCLOCK_FREQ);
                last_late = late;
            }
        }
    }
    return uprobe_throw_next(uprobe, upipe, event, args);
}

static struct upipe *encoder_build_probe(struct encoder *config)
{
    assert(config);

    struct upipe_mgr *upipe_probe_uref_mgr = upipe_probe_uref_mgr_alloc();
    struct upipe *probe_uref = upipe_void_alloc(
        upipe_probe_uref_mgr,
        uprobe_pfx_alloc(
            uprobe_alloc(catch_encoder, uprobe_use(config->common.uprobe)),
            UPROBE_LOG_VERBOSE, "probe"));
    upipe_mgr_release(upipe_probe_uref_mgr);
    assert(probe_uref);

    struct upipe_mgr *upipe_null_mgr = upipe_null_mgr_alloc();
    struct upipe *null = upipe_void_alloc(
        upipe_null_mgr, uprobe_pfx_alloc(uprobe_use(config->common.uprobe),
                                         UPROBE_LOG_VERBOSE, "null"));
    upipe_mgr_release(upipe_null_mgr);
    assert(null);

    upipe_set_output(probe_uref, null);
    upipe_release(null);

    return probe_uref;
}

static struct upipe *encoder_build(struct encoder *config)
{
    uprobe_throw(config->common.uprobe, NULL, UPROBE_FREEZE_UPUMP_MGR);

    struct upipe *ffmt = encoder_build_ffmt(config);
    assert(ffmt);

    struct upipe *enc = encoder_build_encoder(config);
    assert(enc);

    struct upipe *probe = encoder_build_probe(config);
    assert(probe);

    upipe_set_output(ffmt, enc);
    upipe_set_output(enc, probe);
    upipe_release(probe);
    upipe_release(enc);

    uprobe_throw(config->common.uprobe, NULL, UPROBE_THAW_UPUMP_MGR);

    return ffmt;
}

static void encoder_open(struct encoder *encoder)
{
    if (encoder) {
        common_open(&encoder->common);
        encoder->codec = codec_name;
        encoder->hw_type = hw_type;
        encoder->hw_device = hw_device;
        encoder->bitrate = "2500000";
        encoder->deinterlace = true;
        encoder->bit_depth = 8;
        udict_option_add(encoder->options, "bufsize", "7500000");
        udict_option_add(encoder->options, "xcoder-params",
                         "minFramesDelay=1:"
                         "enableAcqLimit=1:"
                         "profile=4:"
                         "hrdEnable=1:"
                         "enableAUD=1:"
                         "repeatHeaders=1:"
                         "EnableRdoQuant=0:"
                         "lookAheadDepth=0:"
                         "cuLevelRCEnable=1:"
                         "intraPeriod=100:"
                         "RcEnable=1:"
                         "bitrate=2500000:"
                         "vbvBufferSize=3000:"
                         "vbvMaxRate=0:"
                         "vbvBufferReencode=1:"
                         "fillerEnable=0");
        encoder->common.upipe = encoder_build(encoder);
        assert(encoder->common.upipe);
    }
}

static struct encoder *encoder_new(const char *name)
{
    assert(name);
    struct encoder *encoder = calloc(1, sizeof (*encoder));
    assert(encoder);
    common_init(&encoder->common, COMMON_TYPE_ENCODER, name);
    encoder->options = udict_alloc(udict_mgr, 0);
    assert(encoder->options);
    return encoder;
}

static void encoder_del(struct encoder *encoder)
{
    if (encoder) {
        common_clean(&encoder->common);
        udict_free(encoder->options);
        free(encoder);
    }
}

/*
 * sink
 */

static int catch_sink(struct uprobe *uprobe, struct upipe *upipe, int event, va_list args)
{
    if (event == UPROBE_PROVIDE_REQUEST) {
        va_list args_copy;

        va_copy(args_copy, args);
        struct urequest *urequest = va_arg(args_copy, struct urequest *);
        if (urequest->type == UREQUEST_FLOW_FORMAT) {
            struct uref *uref = uref_dup(urequest->uref);
            assert(uref);
            uref_pic_flow_set_surface_type(uref, "av.ni_quadra");
            return urequest_provide_flow_format(urequest, uref);
        }
    }
    return uprobe_throw_next(uprobe, upipe, event, args);
}

static struct upipe *sink_build(struct sink *config)
{
    assert(config);
    struct upipe_mgr *upipe_null_mgr = upipe_null_mgr_alloc();
    struct upipe *sink = upipe_void_alloc(
        upipe_null_mgr,
        uprobe_pfx_alloc(
            uprobe_alloc(catch_sink, uprobe_use(config->common.uprobe)),
            UPROBE_LOG_VERBOSE, "null"));
    upipe_mgr_release(upipe_null_mgr);
    return sink;
}

static void sink_open(struct sink *sink)
{
    if (sink) {
        common_open(&sink->common);
        sink->common.upipe = sink_build(sink);
        assert(sink->common.upipe);
    }
}

static struct sink *sink_new(const char *name)
{
    assert(name);

    struct sink *sink = calloc(1, sizeof (*sink));
    assert(sink);
    common_init(&sink->common, COMMON_TYPE_SINK, name);
    return sink;
}

static void sink_del(struct sink *sink)
{
    if (sink) {
        common_clean(&sink->common);
        free(sink);
    }
}

static void quit(void)
{
    common_foreach(common)
        common_close(common);
}

static void sighandler(struct upump *upump)
{
    static bool forced = false;

    if (forced) {
        uprobe_err(uprobe_main, NULL, "exiting...");
        exit(-1);
    }
    uprobe_notice(uprobe_main, NULL, "quiting...");
    forced = true;
    quit();

}

enum netint_option {
    OPTION_HELP = 'h',
    OPTION_VERBOSE = 'v',
    OPTION_QUIET = 'q',
    OPTION_SOURCE = 's',
    OPTION_INPUT = 'i',
    OPTION_DECODER = 'd',
    OPTION_ENCODER = 'e',
    OPTION_SINK = 'S',
    OPTION_CHANGE = 'c',
    OPTION_THREAD = 't',
    OPTION_FPS = 'r',
    OPTION_WIDTH = 'W',
    OPTION_HEIGHT = 'H',
    OPTION_FORMAT = 'f',
    OPTION_HWUPLOAD = 'U',
};

static struct option options[] = {
    { "help",           no_argument,        NULL,   OPTION_HELP },
    { "verbose",        no_argument,        NULL,   OPTION_VERBOSE },
    { "quiet",          no_argument,        NULL,   OPTION_QUIET },
    { "thread",         no_argument,        NULL,   OPTION_THREAD },
    { "source",         required_argument,  NULL,   OPTION_SOURCE },
    { "input",          required_argument,  NULL,   OPTION_INPUT },
    { "decoder",        required_argument,  NULL,   OPTION_DECODER },
    { "encoder",        required_argument,  NULL,   OPTION_ENCODER },
    { "sink",           required_argument,  NULL,   OPTION_SINK },
    { "change",         required_argument,  NULL,   OPTION_CHANGE },
    { "fps",            required_argument,  NULL,   OPTION_FPS },
    { "width",          required_argument,  NULL,   OPTION_WIDTH },
    { "height",         required_argument,  NULL,   OPTION_HEIGHT },
    { "format",         required_argument,  NULL,   OPTION_FORMAT },
    { "hwupload",       required_argument,  NULL,   OPTION_HWUPLOAD },
    { NULL, 0, NULL, 0}
};

static const unsigned nb_options = UBASE_ARRAY_SIZE(options) - 1;

static void usage(const char *name)
{
    fprintf(stderr,
            "usage: %s [options] hw_device\n"
            "options are:\n"
            "-v: be more verbose\n"
            "-q: be more quiet\n"
            "-s name: create a new source\n"
            "-i uri: create a new input\n"
            "-d name: create a new decoder\n"
            "-e name: create a new encoder\n"
            "-S name: create a new sink\n"
            "-c change_count: number of frame before changing output, 0 means disabled (default: 0)\n"
            "-t: use thread for format and encoder\n"
            "-r fps: set frame rate\n"
            "-w width: set the width (default: 1920)\n"
            "-h height: set the height (default: 1080)\n"
            "-f format: set the format (default: yuv420p)\n"
            "-u: source upload to hw\n",
            name);
}

int main(int argc, char *argv[])
{
    const struct uref_pic_flow_format *format = &uref_pic_flow_format_yuv420p;
    unsigned width = 1920;
    unsigned height = 1080;
    struct urational fps = {25, 1};
    bool hwupload = false;
    struct source *current_source = NULL;
    struct encoder *current_encoder = NULL;

    char optstring[2 * nb_options + 1];
    for (unsigned i = 0, j = 0; i < nb_options; i++) {
        const struct option *opt = &options[i];
        if (opt->val < 255) {
            optstring[j++] = opt->val;
            if (opt->has_arg == required_argument)
                optstring[j++] = ':';
        }
    }

    struct upump_mgr *upump_mgr = upump_ev_mgr_alloc_default(0, 0);
    struct umem_mgr *umem_mgr = umem_alloc_mgr_alloc();
    udict_mgr = udict_inline_mgr_alloc(0, umem_mgr, -1, -1);
    uref_mgr = uref_std_mgr_alloc(0, udict_mgr, 0);
    uclock = uclock_std_alloc(0);

    int c;
    while ((c = getopt_long(argc, argv, optstring, options, NULL)) != -1) {
        switch (c) {
            case OPTION_VERBOSE:
                if (uprobe_log_level > UPROBE_LOG_VERBOSE)
                    uprobe_log_level--;
                break;

            case OPTION_QUIET:
                if (uprobe_log_level < UPROBE_LOG_ERROR)
                    uprobe_log_level++;
                break;

            case OPTION_SOURCE:
                current_source = source_new(optarg);
                current_source->format = format;
                current_source->width = width;
                current_source->height = height;
                current_source->fps = fps;
                current_source->progressive = true;
                current_source->overscan = false;
                current_source->hwupload = hwupload;
                break;

            case OPTION_ENCODER:
                current_encoder = encoder_new(optarg);
                current_encoder->format = format;
                current_encoder->width = width;
                current_encoder->height = height;
                current_encoder->fps = fps;
                break;

            case OPTION_SINK:
                sink_new(optarg);
                break;

            case OPTION_CHANGE:
                change_count = atoi(optarg);
                break;

            case OPTION_THREAD:
                threaded = true;
                break;

            case OPTION_WIDTH:
                width = atoi(optarg);
                break;

            case OPTION_HEIGHT:
                height = atoi(optarg);
                break;

            case OPTION_FORMAT:
                format = uref_pic_flow_get_format_by_name(optarg);
                break;

            case OPTION_FPS:
                fps.num = atoi(optarg);
                break;

            case OPTION_HWUPLOAD:
                if (!strcasecmp(optarg, "true") || !strcasecmp(optarg, "yes") || !strcmp(optarg, "1"))
                    hwupload = true;
                else if (!strcasecmp(optarg, "false") || !strcasecmp(optarg, "no") || !strcmp(optarg, "0"))
                    hwupload = false;
                else {
                    fprintf(stderr, "invalid boolean %s\n", optarg);
                    exit(-1);
                }
                break;

            default:
                usage(argv[0]);
                exit(EXIT_FAILURE);
                return 1;
        }
    }

    if (optind < argc)
        hw_device = argv[optind];

    /* create root probe */
    struct uprobe *uprobe = NULL;
    uprobe = uprobe_stdio_alloc(NULL, stderr, uprobe_log_level);
    assert(uprobe);
    uprobe = uprobe_uref_mgr_alloc(uprobe, uref_mgr);
    assert(uprobe);
    uprobe = uprobe_upump_mgr_alloc(uprobe, upump_mgr);
    assert(uprobe);
    uprobe = uprobe_ubuf_mem_alloc(uprobe, umem_mgr, 0, 0);
    assert(uprobe);
    uprobe = uprobe_uclock_alloc(uprobe, uclock);
    assert(uprobe);
    uprobe = uprobe_pthread_upump_mgr_alloc(uprobe);
    assert(uprobe);
    uprobe_pthread_upump_mgr_set(uprobe, upump_mgr);

    uprobe_main = uprobe;

    upipe_av_init(
        true, uprobe_pfx_alloc(uprobe_use(uprobe), uprobe_log_level, "av"));

    common_foreach(common)
    {
        source_open(common_source(common));
        encoder_open(common_encoder(common));
        sink_open(common_sink(common));
    }

    struct upump *sigint_pump = upump_alloc_signal(upump_mgr, sighandler,
            (void *)SIGINT, NULL, SIGINT);
    upump_set_status(sigint_pump, false);
    upump_start(sigint_pump);
    struct upump *sigterm_pump = upump_alloc_signal(upump_mgr, sighandler,
            (void *)SIGTERM, NULL, SIGTERM);
    upump_set_status(sigterm_pump, false);
    upump_start(sigterm_pump);

    uprobe_notice(uprobe, NULL, "starting...");

    upump_mgr_run(upump_mgr, NULL);

    uprobe_notice(uprobe, NULL, "stopped");

    quit();

    struct common *common;
    while ((common = common_pop())) {
        struct source *source = common_source(common);
        struct encoder *encoder = common_encoder(common);
        struct sink *sink = common_sink(common);
        if (source)
            source_del(source);
        else if (sink)
            sink_del(sink);
        else if (encoder)
            encoder_del(encoder);
    }

    upump_free(sigint_pump);
    upump_free(sigterm_pump);

    upipe_av_clean();

    uprobe_release(uprobe);
    uclock_release(uclock);
    uref_mgr_release(uref_mgr);
    udict_mgr_release(udict_mgr);
    umem_mgr_release(umem_mgr);
    upump_mgr_release(upump_mgr);

    return 0;
}
