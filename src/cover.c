/*
 * This file is part of audiodump.
 *
 * Ported from cyanrip's coverart.c (https://github.com/cyanreg/cyanrip),
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later.
 */

#include <errno.h>

#include <libavformat/avformat.h>
#include <libavutil/base64.h>

#include "cover.h"
#include "http.h"
#include "riplog.h"

void ad_cover_free(ad_cover *art)
{
    av_packet_free(&art->pkt);
    avcodec_parameters_free(&art->params);
    av_freep(&art->data);
    art->size = 0;
    av_freep(&art->source_url);
    av_freep(&art->extension);
}

/* cyanrip's demux_image(): the image's codec, and its one packet */
static int demux_image(ad_ctx *ctx, ad_cover *art, const char *content_type)
{
    int ret = 0;
    AVFormatContext *avf = NULL;

    /* Demuxed from memory, as a data: URI, as cyanrip does */
    char header[99];
    snprintf(header, sizeof(header), "data:%s;base64,",
             content_type ? content_type : "application/octet-stream");
    size_t data_len = AV_BASE64_SIZE(art->size);
    char *uri = av_mallocz(strlen(header) + data_len);
    if (!uri)
        return AVERROR(ENOMEM);
    memcpy(uri, header, strlen(header));
    av_base64_encode(uri + strlen(header), data_len, art->data, art->size);

    ret = avformat_open_input(&avf, uri, NULL, NULL);
    av_free(uri);
    if (ret < 0) {
        ad_log(ctx, "Unable to open the cover image: %s!\n", av_err2str(ret));
        goto end;
    }

    ret = avformat_find_stream_info(avf, NULL);
    if (ret < 0) {
        ad_log(ctx, "Unable to get cover image info: %s!\n", av_err2str(ret));
        goto end;
    }

    art->params = avcodec_parameters_alloc();
    if (!art->params) {
        ret = AVERROR(ENOMEM);
        goto end;
    }
    avcodec_parameters_copy(art->params, avf->streams[0]->codecpar);

    /* Output extension guesswork */
    av_freep(&art->extension);
    if (art->params->codec_id == AV_CODEC_ID_MJPEG) {
        art->extension = av_strdup("jpg");
    } else if (art->params->codec_id == AV_CODEC_ID_PNG) {
        art->extension = av_strdup("png");
    } else if (art->params->codec_id == AV_CODEC_ID_WEBP) {
        art->extension = av_strdup("webp");
    } else if (art->params->codec_id != AV_CODEC_ID_NONE) {
        art->extension = av_strdup(avcodec_get_name(art->params->codec_id));
    } else {
        ret = AVERROR(EINVAL);
        ad_log(ctx, "Error demuxing cover image: %s!\n", av_err2str(ret));
        goto end;
    }

    art->pkt = av_packet_alloc();
    if (!art->pkt) {
        ret = AVERROR(ENOMEM);
        goto end;
    }

    ret = av_read_frame(avf, art->pkt);
    if (ret < 0)
        ad_log(ctx, "Error demuxing cover image: %s!\n", av_err2str(ret));

end:
    avformat_close_input(&avf);
    return ret;
}

int ad_cover_fetch(ad_ctx *ctx)
{
    const char *release_id = dict_get(ctx->meta, "musicbrainz_albumid");
    if (!release_id)
        return 0;

    char url[512];
    snprintf(url, sizeof(url), "%s/%s/front", ad_url_coverart(), release_id);

    ad_log_term(ctx, "Downloading front cover art...\n");

    ad_http_resp r;
    if (ad_http_get(url, 0, &r) < 0) {
        ad_log_term(ctx, "Unable to get cover art \"front\": %s!\n", r.error);
        ad_http_resp_free(&r);
        return 0;
    }
    if (r.status >= 400 || !r.size) {
        ad_log_term(ctx, "Unable to get cover art \"front\": not found!\n");
        ad_http_resp_free(&r);
        return 0;
    }

    ad_cover *art = &ctx->cover;
    art->data = r.data;
    art->size = r.size;
    art->source_url = r.effective_url;
    r.data = NULL;
    r.effective_url = NULL;

    int ret = demux_image(ctx, art, r.content_type);
    ad_http_resp_free(&r);
    if (ret < 0) {
        ad_cover_free(art);
        return 0;
    }

    ctx->have_cover = 1;
    return 0;
}

int ad_cover_save(ad_ctx *ctx, const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        int err = AVERROR(errno);
        ad_error(ctx, "Couldn't open %s for writing: %s!\n", path, av_err2str(err));
        return err;
    }
    size_t w = fwrite(ctx->cover.data, 1, ctx->cover.size, f);
    if (fclose(f) || w != ctx->cover.size) {
        ad_error(ctx, "Error writing \"%s\"!\n", path);
        return AVERROR(EIO);
    }
    return 0;
}
