/*
 * This file is part of audiodump.
 */

#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <curl/curl.h>

#include <libavutil/mem.h>
#include <libavutil/avstring.h>
#include <libavutil/error.h>

#include "http.h"
#include "util.h"
#include "config.h"

static pthread_mutex_t mb_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t mb_last_request = 0;
static char user_agent[512] = "audiodump/" PROJECT_VERSION_STRING;
static pthread_once_t curl_once = PTHREAD_ONCE_INIT;

static void curl_init_once(void)
{
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

void ad_http_set_contact(const char *contact)
{
    if (contact && contact[0])
        snprintf(user_agent, sizeof(user_agent), "audiodump/%s ( %s )",
                 PROJECT_VERSION_STRING, contact);
}

const char *ad_http_user_agent(void)
{
    return user_agent;
}

static const char *env_or(const char *name, const char *def)
{
    const char *v = getenv(name);
    return v && v[0] ? v : def;
}

const char *ad_url_musicbrainz(void)
{
    return env_or("AUDIODUMP_MB_URL", "https://musicbrainz.org/ws/2");
}

const char *ad_url_coverart(void)
{
    return env_or("AUDIODUMP_CAA_URL", "https://coverartarchive.org/release");
}

const char *ad_url_accurip(void)
{
    return env_or("AUDIODUMP_AR_URL", "http://www.accuraterip.com/accuraterip");
}

static size_t receive_data(void *buffer, size_t size, size_t nb, void *opaque)
{
    ad_http_resp *r = opaque;

    uint8_t *data = av_realloc(r->data, r->size + (size * nb) + 1);
    if (!data)
        return 0;

    memcpy(data + r->size, buffer, size * nb);
    r->data = data;
    r->size += size * nb;
    r->data[r->size] = '\0';

    return size * nb;
}

int ad_http_get(const char *url, int flags, ad_http_resp *r)
{
    char errbuf[CURL_ERROR_SIZE] = { 0 };
    memset(r, 0, sizeof(*r));

    pthread_once(&curl_once, curl_init_once);

    if (flags & AD_HTTP_MUSICBRAINZ) {
        pthread_mutex_lock(&mb_lock);
        int64_t wait = mb_last_request + 1000000 - ad_time_us();
        if (mb_last_request && wait > 0) {
            struct timespec ts = { wait / 1000000, (wait % 1000000) * 1000 };
            nanosleep(&ts, NULL);
        }
        mb_last_request = ad_time_us();
        pthread_mutex_unlock(&mb_lock);
    }

    CURL *curl = curl_easy_init();
    if (!curl) {
        snprintf(r->error, sizeof(r->error), "could not init libcurl");
        return AVERROR(ENOMEM);
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receive_data);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, r);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    CURLcode res = curl_easy_perform(curl);
    r->curl_code = res;
    if (res != CURLE_OK) {
        snprintf(r->error, sizeof(r->error), "%s",
                 errbuf[0] ? errbuf : curl_easy_strerror(res));
        size_t l = strlen(r->error);
        if (l && r->error[l - 1] == '\n')
            r->error[l - 1] = '\0';
        curl_easy_cleanup(curl);
        return AVERROR_EXTERNAL;
    }

    char *ct = NULL, *eu = NULL;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &r->status);
    curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &ct);
    curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &eu);
    r->content_type = ct ? av_strdup(ct) : NULL;
    r->effective_url = eu ? av_strdup(eu) : NULL;
    if (r->status >= 400)
        snprintf(r->error, sizeof(r->error), "HTTP status %ld", r->status);

    curl_easy_cleanup(curl);
    return 0;
}

void ad_http_resp_free(ad_http_resp *r)
{
    av_freep(&r->data);
    av_freep(&r->content_type);
    av_freep(&r->effective_url);
    r->size = 0;
}
