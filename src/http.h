/*
 * This file is part of audiodump.
 *
 * The one place audiodump talks HTTP to others: AccurateRip, MusicBrainz and
 * the Cover Art Archive, with audiodump's User-Agent.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct ad_http_resp {
    int curl_code;          /* CURLcode, 0 when the transfer itself worked */
    long status;            /* HTTP status */
    char *content_type;
    char *effective_url;
    uint8_t *data;          /* Kept NUL-terminated */
    size_t size;
    char error[256];
} ad_http_resp;

enum ad_http_flags {
    AD_HTTP_MUSICBRAINZ = 1 << 0, /* At most one request a second, as MusicBrainz asks */
};

/* 0 when a response came, whatever its status; <0 when none did */
int ad_http_get(const char *url, int flags, ad_http_resp *r);
void ad_http_resp_free(ad_http_resp *r);

/* Contact details MusicBrainz likes in the User-Agent, optional */
void ad_http_set_contact(const char *contact);
const char *ad_http_user_agent(void);

/* Base URLs, overridable from the environment for tests:
 * AUDIODUMP_MB_URL, AUDIODUMP_CAA_URL, AUDIODUMP_AR_URL */
const char *ad_url_musicbrainz(void);
const char *ad_url_coverart(void);
const char *ad_url_accurip(void);
