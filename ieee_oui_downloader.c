#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <curl/curl.h>
#ifdef _WIN32
#include <windows.h>
#define process_id() ((unsigned long)GetCurrentProcessId())
#else
#include <unistd.h>
#define process_id() ((unsigned long)getpid())
#endif

#define VERSION "1.1.0"
#define DEFAULT_BASE_URL "https://standards-oui.ieee.org"
// IEEE rejects requests with a generic libcurl user agent (HTTP 418)
#define USER_AGENT "ieee_oui_downloader/" VERSION " (+https://github.com/jcole-sec/ieee_oui_downloader)"
// Every IEEE registry file starts with this header
#define CSV_HEADER "Registry,Assignment,"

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

// Replace a file in one step, so the old copy survives if this fails
static int replace_file(const char *from, const char *to) {
#ifdef _WIN32
    // rename() does not overwrite on Windows
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
#else
    return rename(from, to);
#endif
}

// Download to a temporary file and replace the output only once it is verified,
// so a failed download never damages an existing file. Returns 0 on success.
static int download_file(CURL *curl, const char *url, const char *filename) {
    char error[CURL_ERROR_SIZE] = "";

    FILE *file = create_partial(filename);
    if(!file) {
        return 1;
    }

    // The default write callback writes to the FILE given as CURLOPT_WRITEDATA
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, file);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error);
    CURLcode res = curl_easy_perform(curl);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, NULL);

    // Buffered data may only fail to reach the disk here
    int write_failed = fclose(file) != 0;

    if(res != CURLE_OK) {
        (void)fprintf(stderr, "%s: %s\n", filename, error[0] ? error : curl_easy_strerror(res));
    } else if(write_failed) {
        perror(partial);
    } else if(!is_registry_csv(partial)) {
        (void)fprintf(stderr, "%s: the server did not return an IEEE registry file\n", filename);
    } else if(replace_file(partial, filename) != 0) {
        (void)fprintf(stderr, "%s: could not replace the existing file\n", filename);
    } else {
        partial_exists = 0;
        return 0;
    }

    (void)remove(partial);
    partial_exists = 0;
    return 1;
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

    if(argc == 2 && strcmp(argv[1], "--version") == 0) {
        (void)printf("ieee_oui_downloader %s\n", VERSION);
        return 0;
    }
    if(argc == 3 && strcmp(argv[1], "--base-url") == 0) {
        base_url = argv[2];
    } else if(argc != 1) {
        (void)fprintf(stderr, "Usage: %s [--base-url URL | --version]\n", argv[0]);
        return 2;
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
        failed += download_file(curl, url, registries[i].filename);
    }

    curl_easy_cleanup(curl);
    curl_global_cleanup();

    if(failed > 0) {
        (void)fprintf(stderr, "%d of %d files could not be downloaded. Existing copies were kept.\n",
                failed, count);
        return 1;
    }
    (void)printf("All files downloaded successfully.\n");
    return 0;
}
