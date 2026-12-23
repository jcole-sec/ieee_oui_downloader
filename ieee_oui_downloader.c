#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <curl/curl.h>
#ifdef _WIN32
#include <sys/utime.h>
#include <windows.h>
#define process_id() ((unsigned long)GetCurrentProcessId())
#define sleep_seconds(seconds) Sleep((DWORD)(seconds) * 1000)
#else
#include <unistd.h>
#include <utime.h>
#define process_id() ((unsigned long)getpid())
#define sleep_seconds(seconds) (void)sleep((unsigned int)(seconds))
#endif

#define VERSION "1.1.0"
#define DEFAULT_BASE_URL "https://standards-oui.ieee.org"
// IEEE rejects requests with a generic libcurl user agent (HTTP 418)
#define USER_AGENT "ieee_oui_downloader/" VERSION " (+https://github.com/jcole-sec/ieee_oui_downloader)"
// Every IEEE registry file starts with this header
#define CSV_HEADER "Registry,Assignment,"
// Tries per file, waiting 2 and then 4 seconds in between
#define MAX_ATTEMPTS 3
#define FIRST_RETRY_DELAY 2
// Do not wait longer than this when the server asks for a delay
#define MAX_RETRY_DELAY 60

struct Registry {
    const char *path;
    const char *filename;
};

static const struct Registry registries[] = {
    {"/oui/oui.csv", "oui.csv"},
    {"/cid/cid.csv", "cid.csv"},
    {"/iab/iab.csv", "iab.csv"},
    {"/oui28/mam.csv", "mam.csv"},
    {"/oui36/oui36.csv", "oui36.csv"},
};

// The temporary file being written, removed if the run is interrupted
static char partial[256];
static volatile sig_atomic_t partial_exists = 0;

#ifndef _WIN32
static void handle_interrupt(int signal_number) {
    if(partial_exists) {
        (void)unlink(partial);
    }
    // Stop the way the signal normally would
    (void)signal(signal_number, SIG_DFL);
    (void)raise(signal_number);
}

static void remove_partial_on(int signal_number) {
    // Keep ignoring signals that the caller chose to ignore, as nohup does
    if(signal(signal_number, handle_interrupt) == SIG_IGN) {
        (void)signal(signal_number, SIG_IGN);
    }
}
#endif

// Create a temporary file that no other run is using, and store its name in partial
static FILE *create_partial(const char *filename) {
    for(int attempt = 0; attempt < 100; attempt++) {
        int length = snprintf(partial, sizeof(partial), "%s.%lu-%d.part", filename, process_id(), attempt);
        if(length < 0 || (size_t)length >= sizeof(partial)) {
            (void)fprintf(stderr, "%s: the file name is too long\n", filename);
            return NULL;
        }
        // "x" fails if the file exists. Process ids can repeat across containers.
        FILE *file = fopen(partial, "wbx");
        if(file) {
            partial_exists = 1;
            return file;
        }
        if(errno != EEXIST) {
            break;
        }
    }
    perror(partial);
    return NULL;
}

// Check that the file starts with the expected CSV header
static int is_registry_csv(const char *filename) {
    char start[sizeof(CSV_HEADER)] = {0};
    FILE *file = fopen(filename, "rb");
    if(!file) {
        return 0;
    }
    size_t length = fread(start, 1, sizeof(start) - 1, file);
    (void)fclose(file);
    return length == sizeof(start) - 1 && strcmp(start, CSV_HEADER) == 0;
}

// Ask the server to send the file only if it differs from the local copy, which
// carries the server's modification time. Returns the header, or NULL to download
// regardless. CURLOPT_TIMECONDITION is not used, because it would also accept any
// local copy that is newer, such as one that was edited or copied.
static struct curl_slist *unchanged_condition(const char *filename) {
    static const char *const days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    char header[128];
    struct stat info;
    if(!is_registry_csv(filename) || stat(filename, &info) != 0) {
        return NULL;
    }
    const struct tm *utc = gmtime(&info.st_mtime);
    if(!utc) {
        return NULL;
    }
    (void)snprintf(header, sizeof(header), "If-Modified-Since: %s, %02d %s %04d %02d:%02d:%02d GMT",
                   days[utc->tm_wday], utc->tm_mday, months[utc->tm_mon], utc->tm_year + 1900,
                   utc->tm_hour, utc->tm_min, utc->tm_sec);
    return curl_slist_append(NULL, header);
}

// Give the file the server's modification time, so the next run can tell whether it
// changed. Without it the next run just downloads the file again.
static void copy_server_time(CURL *curl, const char *filename) {
    long modified = -1;
    if(curl_easy_getinfo(curl, CURLINFO_FILETIME, &modified) == CURLE_OK && modified >= 0) {
#ifdef _WIN32
        struct _utimbuf times = {modified, modified};
        (void)_utime(filename, &times);
#else
        struct utimbuf times = {modified, modified};
        (void)utime(filename, &times);
#endif
    }
}

// Replace a file in one step, so the old copy survives if this fails
static int replace_file(const char *from, const char *to) {
#ifdef _WIN32
    // rename() does not overwrite on Windows
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
#else
    return rename(from, to);
#endif
}

// Decide whether trying again could help: true for network trouble and overloaded
// servers, false for lasting problems such as a missing file or a bad certificate
static int is_temporary(CURL *curl, CURLcode res) {
    long status = 0;
    switch(res) {
        case CURLE_COULDNT_RESOLVE_HOST:
        case CURLE_COULDNT_CONNECT:
        case CURLE_OPERATION_TIMEDOUT:
        case CURLE_SSL_CONNECT_ERROR:
        case CURLE_SEND_ERROR:
        case CURLE_RECV_ERROR:
        case CURLE_GOT_NOTHING:
        case CURLE_PARTIAL_FILE:
            return 1;
        case CURLE_HTTP_RETURNED_ERROR:
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
            return status == 408 || status == 429 || status == 500 || status == 502 ||
                   status == 503 || status == 504;
        default:
            return 0;
    }
}

// The delay the server asked for in seconds, or 0
static long requested_delay(CURL *curl) {
#if LIBCURL_VERSION_NUM >= 0x074200
    curl_off_t delay = 0;
    if(curl_easy_getinfo(curl, CURLINFO_RETRY_AFTER, &delay) == CURLE_OK && delay > 0) {
        return delay > MAX_RETRY_DELAY ? MAX_RETRY_DELAY + 1 : (long)delay;
    }
#else
    (void)curl;
#endif
    return 0;
}

// Download to a temporary file and replace the output only once it is verified,
// so a failed download never damages an existing file. Returns 0 on success, and
// sets unchanged if the server confirmed that the local copy is current.
// On failure, retry_delay is the time to wait before trying again, or -1 if that
// would not help.
static int download_once(CURL *curl, const char *url, const char *filename, int force,
                         int *unchanged, long *retry_delay) {
    char error[CURL_ERROR_SIZE] = "";
    long status = 0;
    *retry_delay = -1;
    *unchanged = 0;

    FILE *file = create_partial(filename);
    if(!file) {
        return 1;
    }

    struct curl_slist *condition = force ? NULL : unchanged_condition(filename);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, condition);

    // The default write callback writes to the FILE given as CURLOPT_WRITEDATA
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, file);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error);
    CURLcode res = curl_easy_perform(curl);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, NULL);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, NULL);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    *unchanged = condition && res == CURLE_OK && status == 304;
    curl_slist_free_all(condition);

    // Buffered data may only fail to reach the disk here
    int write_failed = fclose(file) != 0;

    if(res != CURLE_OK) {
        (void)fprintf(stderr, "%s: %s\n", filename, error[0] ? error : curl_easy_strerror(res));
        if(!write_failed && is_temporary(curl, res)) {
            *retry_delay = requested_delay(curl);
        }
    } else if(*unchanged) {
        (void)remove(partial);
        partial_exists = 0;
        return 0;
    } else if(write_failed) {
        perror(partial);
    } else if(!is_registry_csv(partial)) {
        (void)fprintf(stderr, "%s: the server did not return an IEEE registry file\n", filename);
    } else {
        copy_server_time(curl, partial);
        if(replace_file(partial, filename) == 0) {
            partial_exists = 0;
            return 0;
        }
        (void)fprintf(stderr, "%s: could not replace the existing file\n", filename);
    }

    (void)remove(partial);
    partial_exists = 0;
    return 1;
}

// Download a file, retrying temporary failures. Once a file has used every attempt,
// max_attempts drops to 1 so an outage does not hold up each remaining file.
static int download_file(CURL *curl, const char *url, const char *filename, int force,
                         int *unchanged, int *max_attempts) {
    long delay = FIRST_RETRY_DELAY;
    for(int attempt = 1;; attempt++, delay *= 2) {
        long wait;
        if(download_once(curl, url, filename, force, unchanged, &wait) == 0) {
            return 0;
        }
        if(wait < 0 || wait > MAX_RETRY_DELAY) {
            return 1;
        }
        if(attempt >= *max_attempts) {
            *max_attempts = 1;
            return 1;
        }
        if(wait < delay) {
            wait = delay;
        }
        (void)fprintf(stderr, "%s: trying again in %ld seconds\n", filename, wait);
        sleep_seconds(wait);
    }
}

static CURL *create_session(void) {
    CURL *curl = curl_easy_init();
    if(!curl) {
        return NULL;
    }
    curl_easy_setopt(curl, CURLOPT_USERAGENT, USER_AGENT);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_FILETIME, 1L);
    // Never follow a redirect to an unencrypted or non-HTTP address
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, (long)CURLPROTO_HTTPS);
#endif
    // Give up when connecting takes too long or the transfer stalls
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 60L);
    return curl;
}

int main(int argc, char *argv[]) {
    const char *base_url = DEFAULT_BASE_URL;
    int count = sizeof(registries) / sizeof(registries[0]);
    int failed = 0;
    int current = 0;
    int force = 0;
    int max_attempts = MAX_ATTEMPTS;

    if(argc == 2 && strcmp(argv[1], "--version") == 0) {
        (void)printf("ieee_oui_downloader %s\n", VERSION);
        return 0;
    }
    for(int i = 1; i < argc; i++) {
        if(strcmp(argv[i], "--force") == 0) {
            force = 1;
        } else if(strcmp(argv[i], "--base-url") == 0 && i + 1 < argc) {
            base_url = argv[++i];
        } else {
            (void)fprintf(stderr, "Usage: %s [--force] [--base-url URL]\n       %s --version\n",
                          argv[0], argv[0]);
            return 2;
        }
    }

    // The registry paths start with a slash
    int base_length = (int)strlen(base_url);
    while(base_length > 0 && base_url[base_length - 1] == '/') {
        base_length--;
    }

#ifndef _WIN32
    remove_partial_on(SIGINT);
    remove_partial_on(SIGTERM);
    remove_partial_on(SIGHUP);
#endif

    if(curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        (void)fprintf(stderr, "Could not initialize libcurl\n");
        return 1;
    }
    CURL *curl = create_session();
    if(!curl) {
        (void)fprintf(stderr, "Could not create a libcurl session\n");
        curl_global_cleanup();
        return 1;
    }

    for(int i = 0; i < count; i++) {
        char url[2048];
        int length = snprintf(url, sizeof(url), "%.*s%s", base_length, base_url, registries[i].path);
        if(length < 0 || (size_t)length >= sizeof(url)) {
            (void)fprintf(stderr, "The base URL is too long\n");
            failed = count;
            break;
        }
        (void)printf("Downloading %s...\n", url);
        (void)fflush(stdout);
        int unchanged = 0;
        failed += download_file(curl, url, registries[i].filename, force, &unchanged, &max_attempts);
        if(unchanged) {
            (void)printf("%s is already up to date.\n", registries[i].filename);
            current++;
        }
    }

    curl_easy_cleanup(curl);
    curl_global_cleanup();

    if(failed > 0) {
        (void)fprintf(stderr, "%d of %d files could not be downloaded. Existing copies were kept.\n",
                failed, count);
        return 1;
    }
    if(current == count) {
        (void)printf("All files are already up to date.\n");
    } else {
        (void)printf("All files downloaded successfully.\n");
    }
    return 0;
}
