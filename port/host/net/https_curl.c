/* host/net/https.h on Linux: libcurl, with the system's certificates (its proxy settings come from
 * the environment, as WinHTTP's do from the system's). */
#include "https.h"

#include <curl/curl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pthread_once_t curl_started = PTHREAD_ONCE_INIT;

/* libcurl wants one global setup before any handle (its own threads, its locks). */
static void start_curl(void)
{
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

/* What every request here sets: the address, who asks, and how long each step may take -- the
 * connect's wait is the timeout itself, and a transfer that stalls for it too is given up on (as
 * WinHTTP's per-call receive timeouts do). */
static void set_common(CURL *curl, const char *url, const char *agent, int timeout_ms)
{
    curl_easy_setopt(curl, CURLOPT_URL, url);
    if (agent != NULL && agent[0] != '\0') {
        curl_easy_setopt(curl, CURLOPT_USERAGENT, agent);
    }
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L); /* a release's file is served from another address */
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, (long)timeout_ms);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, timeout_ms > 0 ? (long)(timeout_ms / 1000) + 1 : 2L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L); /* no signals from inside the library */
}

/* The answer's status code as libcurl saw it: -1 when there is none. */
static long status_of(CURL *curl)
{
    long status = -1;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    return status;
}

struct Body {
    char *data;
    size_t size;
};

/* Appends a piece of the body (the get's answer) to `body`. */
static size_t collect(void *contents, size_t size, size_t nmemb, void *userp)
{
    struct Body *body = (struct Body *)userp;
    const size_t total = size * nmemb;
    char *grown = (char *)realloc(body->data, body->size + total + 1u);
    if (grown == NULL) {
        return 0; /* out of memory: the transfer stops */
    }
    memcpy(grown + body->size, contents, total);
    body->data = grown;
    body->size += total;
    return total;
}

char *khdays_https_get(const char *url, const char *agent, int timeout_ms)
{
    struct Body body;
    CURL *curl;
    CURLcode done;
    struct curl_slist *headers = NULL;
    pthread_once(&curl_started, start_curl);
    curl = curl_easy_init();
    if (curl == NULL) {
        return NULL;
    }
    memset(&body, 0, sizeof(body));
    set_common(curl, url, agent, timeout_ms);
    headers = curl_slist_append(headers, "Accept: application/vnd.github+json");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, collect);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    done = curl_easy_perform(curl);
    if (done != CURLE_OK || status_of(curl) != 200L) {
        free(body.data);
        body.data = NULL;
    } else if (body.data == NULL) { /* an answer with no body of its own: the empty string */
        body.data = (char *)malloc(1);
        if (body.data != NULL) {
            body.data[0] = '\0';
        }
    } else {
        body.data[body.size] = '\0';
    }
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return body.data;
}

struct Writing {
    FILE *file;
    long long done;
    KhdaysDownloadProgress progress;
    void *context;
    int gave_up;
};

/* Writes a piece of the download to its file, telling `writing` how far it has got. */
static size_t write_piece(void *contents, size_t size, size_t nmemb, void *userp)
{
    struct Writing *writing = (struct Writing *)userp;
    const size_t total = size * nmemb;
    if (fwrite(contents, 1, total, writing->file) != total) {
        return 0; /* the disk is full or worse: the transfer stops */
    }
    writing->done += (long long)total;
    if (writing->progress != NULL && writing->progress(writing->context, writing->done)) {
        writing->gave_up = 1;
        return 0; /* given up: libcurl ends the transfer */
    }
    return total;
}

int khdays_https_download(const char *url, const char *agent, const char *path, int timeout_ms,
                          KhdaysDownloadProgress progress, void *context)
{
    struct Writing writing;
    CURL *curl;
    CURLcode done;
    FILE *file;
    pthread_once(&curl_started, start_curl);
    file = fopen(path, "wb"); /* made anew, as the header says */
    if (file == NULL) {
        return 0;
    }
    curl = curl_easy_init();
    if (curl == NULL) {
        fclose(file);
        remove(path);
        return 0;
    }
    writing.file = file;
    writing.done = 0;
    writing.progress = progress;
    writing.context = context;
    writing.gave_up = 0;
    set_common(curl, url, agent, timeout_ms);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_piece);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &writing);
    done = curl_easy_perform(curl);
    fclose(file);
    if (done == CURLE_OK && !writing.gave_up && status_of(curl) == 200L) {
        curl_easy_cleanup(curl);
        return 1; /* the whole body is written */
    }
    remove(path); /* a failure, or given up on: no half-file left behind */
    curl_easy_cleanup(curl);
    return 0;
}