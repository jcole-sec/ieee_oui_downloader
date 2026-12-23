#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <curl/curl.h>
#ifdef _WIN32
#include <direct.h>
#include <sys/utime.h>
#include <windows.h>
#define change_folder(path) _chdir(path)
#define process_id() ((unsigned long)GetCurrentProcessId())
#define sleep_seconds(seconds) Sleep((DWORD)(seconds) * 1000)
#else
#include <unistd.h>
#include <utime.h>
#define change_folder(path) chdir(path)
#define process_id() ((unsigned long)getpid())
#define sleep_seconds(seconds) (void)sleep((unsigned int)(seconds))
#endif

#define VERSION "1.3.0"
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
    int digits; // length of the assigned prefixes in hex digits
};

static const struct Registry registries[] = {
    {"/oui/oui.csv", "oui.csv", 6},
    {"/cid/cid.csv", "cid.csv", 6},
    {"/iab/iab.csv", "iab.csv", 9},
    {"/oui28/mam.csv", "mam.csv", 7},
    {"/oui36/oui36.csv", "oui36.csv", 9},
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

// Check whether the local copy has exactly the modification time and size that the
// server reports. The comparison is made here rather than with If-Modified-Since,
// because servers may also accept a newer local copy, such as an edited one.
static int is_unchanged(CURL *curl, const char *url, const char *filename) {
    struct stat info;
    long status = 0;
    long modified = -1;
    curl_off_t size = -1;
    if(!is_registry_csv(filename) || stat(filename, &info) != 0) {
        return 0;
    }
    // Request only the headers
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    CURLcode res = curl_easy_perform(curl);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    if(res != CURLE_OK) {
        return 0;
    }
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_getinfo(curl, CURLINFO_FILETIME, &modified);
    curl_easy_getinfo(curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &size);
    return status == 200 && modified >= 0 && info.st_mtime == modified && info.st_size == size;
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
    // The answer of the server decides, if there was one. Some versions of libcurl, such as
    // the one in macOS, report an HTTP error over HTTP/2 as a failed connection.
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    if(status >= 400) {
        return status == 408 || status == 429 || status == 500 || status == 502 ||
               status == 503 || status == 504;
    }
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
// so a failed download never damages an existing file. Returns 0 on success.
// On failure, retry_delay is the time to wait before trying again, or -1 if that
// would not help.
static int download_once(CURL *curl, const char *url, const char *filename, long *retry_delay) {
    char error[CURL_ERROR_SIZE] = "";
    *retry_delay = -1;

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
        if(!write_failed && is_temporary(curl, res)) {
            *retry_delay = requested_delay(curl);
        }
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
static int download_file(CURL *curl, const char *url, const char *filename, int *max_attempts) {
    long delay = FIRST_RETRY_DELAY;
    for(int attempt = 1;; attempt++, delay *= 2) {
        long wait;
        if(download_once(curl, url, filename, &wait) == 0) {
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

#define MAC_DIGITS 12
#define MIN_DIGITS 6
#define COLUMNS 4

// Read a MAC address, or at least its first 6 digits, as uppercase hex digits.
// Accepts 286FB9123456, 28:6F:B9:12:34:56, 28-6F-B9-12-34-56 and 286F.B912.3456.
// Returns the number of digits, or 0 if the address is not valid.
static int parse_mac(const char *text, char digits[MAC_DIGITS + 1]) {
    static const char hex[] = "0123456789ABCDEFabcdef";
    char separator = '\0';
    int count = 0;
    int group = 0; // digits since the last separator
    for(; *text; text++) {
        const char *found = strchr(hex, *text);
        if(found) {
            if(count == MAC_DIGITS) {
                return 0;
            }
            size_t value = (size_t)(found - hex);
            digits[count++] = hex[value < 16 ? value : value - 6];
            group++;
            continue;
        }
        // Groups must be complete, so 1:2:3:4:5:6 is not mistaken for 123456
        int expected = *text == '.' ? 4 : 2;
        if(!strchr(":-.", *text) || group != expected || (separator && *text != separator) ||
           (!separator && count != group)) {
            return 0;
        }
        separator = *text;
        group = 0;
    }
    digits[count] = '\0';
    if(count < MIN_DIGITS || (separator && (group == 0 || group > (separator == '.' ? 4 : 2)))) {
        return 0;
    }
    return count;
}

// Read one CSV record. Quoted fields may contain commas, line breaks and doubled
// quotes. Control characters become spaces, so the data cannot affect the terminal,
// and spaces around a field are removed.
// Returns 0 at the end of the file.
static int read_record(FILE *file, char fields[COLUMNS][512]) {
    int column = 0;
    size_t length = 0;
    int quoted = 0;
    int c = getc(file);
    if(c == EOF) {
        return 0;
    }
    for(int i = 0; i < COLUMNS; i++) {
        fields[i][0] = '\0';
    }
    for(; c != EOF; c = getc(file)) {
        if(c == '"') {
            if(!quoted) {
                quoted = 1;
                continue;
            }
            c = getc(file);
            if(c != '"') {
                quoted = 0;
                if(c == EOF) {
                    break;
                }
                (void)ungetc(c, file);
                continue;
            }
        } else if(!quoted && c == ',') {
            column++;
            length = 0;
            continue;
        } else if(!quoted && c == '\n') {
            break;
        }
        if(c < 0x20 || c == 0x7f) {
            c = ' ';
        }
        if(c == ' ' && length == 0) {
            continue;
        }
        if(column < COLUMNS && length < sizeof(fields[0]) - 1) {
            fields[column][length++] = (char)c;
            fields[column][length] = '\0';
        }
    }
    for(int i = 0; i < COLUMNS; i++) {
        length = strlen(fields[i]);
        while(length > 0 && fields[i][length - 1] == ' ') {
            fields[i][--length] = '\0';
        }
    }
    return 1;
}

static void print_owner(char fields[COLUMNS][512], int entered_digits) {
    const char *assignment = fields[1];
    (void)printf("%s\n  Block:   ", fields[2]);
    for(int i = 0; assignment[i]; i++) {
        (void)printf("%s%c", i > 0 && i % 2 == 0 ? ":" : "", assignment[i]);
    }
    (void)printf(" (%s, %d bits)\n", fields[0], (int)strlen(assignment) * 4);
    if(fields[3][0]) {
        (void)printf("  Address: %s\n", fields[3]);
    }
    if(entered_digits < 9 && strcmp(fields[2], "IEEE Registration Authority") == 0) {
        (void)printf("  This block is divided into smaller ones. Enter the full address to find the owner.\n");
    }
}

// Print every owner of a prefix of the given length. Returns how many there are, or
// -1 if a file could not be read.
static int print_owners(const char *digits, int entered_digits, int prefix_digits) {
    int found = 0;
    for(size_t i = 0; i < sizeof(registries) / sizeof(registries[0]); i++) {
        char fields[COLUMNS][512];
        if(registries[i].digits != prefix_digits || entered_digits < prefix_digits) {
            continue;
        }
        FILE *file = fopen(registries[i].filename, "rb");
        if(!file) {
            perror(registries[i].filename);
            return -1;
        }
        while(read_record(file, fields)) {
            if(strlen(fields[1]) == (size_t)prefix_digits &&
               strncmp(fields[1], digits, (size_t)prefix_digits) == 0) {
                print_owner(fields, entered_digits);
                found++;
            }
        }
        int read_failed = ferror(file);
        (void)fclose(file);
        if(read_failed) {
            (void)fprintf(stderr, "%s: could not read the file\n", registries[i].filename);
            return -1;
        }
    }
    return found;
}

// Show who a MAC address is registered to, using the downloaded files.
// Returns 0 if it was found, 1 if not and 2 on an error, like grep.
static int lookup(const char *text) {
    static const int lengths[] = {9, 7, 6}; // small blocks lie inside larger ones
    static const char hex[] = "0123456789ABCDEF";
    char digits[MAC_DIGITS + 1];
    int count = parse_mac(text, digits);
    if(count == 0) {
        (void)fprintf(stderr, "Not a MAC address, or shorter than %d digits: %s\n", MIN_DIGITS, text);
        return 2;
    }
    // A missing file could hide the real owner, so all of them are required
    for(size_t i = 0; i < sizeof(registries) / sizeof(registries[0]); i++) {
        if(!is_registry_csv(registries[i].filename)) {
            (void)fprintf(stderr, "%s: missing or damaged. Run the program without --lookup to download it.\n",
                          registries[i].filename);
            return 2;
        }
    }

    // The last two bits of the first byte mark group and locally administered addresses
    unsigned int flags = (unsigned int)(strchr(hex, digits[1]) - hex);
    for(;;) {
        for(size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
            int found = print_owners(digits, count, lengths[i]);
            if(found != 0) {
                return found > 0 ? 0 : 2;
            }
        }
        if((flags & 1U) == 0) {
            break;
        }
        // Group addresses belong to the owner of the same address without the group bit
        flags &= ~1U;
        digits[1] = hex[flags];
    }

    if(flags & 2U) {
        (void)printf("%s is not registered. It is a locally administered address, such as a randomized one.\n", text);
    } else {
        (void)printf("%s is not registered.\n", text);
    }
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

static void print_usage(FILE *output, const char *program) {
    (void)fprintf(output,
                  "Usage: %s [--dir FOLDER] [--force] [--base-url URL]\n"
                  "       %s [--dir FOLDER] --lookup MAC\n"
                  "       %s --help | --version\n",
                  program, program, program);
}

static void print_help(const char *program) {
    print_usage(stdout, program);
    (void)printf("\n"
                 "Downloads the IEEE registries of MAC address blocks, or shows who a MAC address\n"
                 "is registered to.\n"
                 "\n"
                 "  --dir FOLDER    keep the files in this folder instead of the current one\n"
                 "  --force         download files again that have not changed\n"
                 "  --base-url URL  download from a mirror (default: " DEFAULT_BASE_URL ")\n"
                 "  --lookup MAC    show the owner of an address, using the downloaded files\n"
                 "  --help          show this help\n"
                 "  --version       show the version\n");
}

int main(int argc, char *argv[]) {
    const char *folder = NULL;
    const char *address = NULL;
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
    if(argc == 2 && strcmp(argv[1], "--help") == 0) {
        print_help(argv[0]);
        return 0;
    }
    int downloads_only = 0; // options that make no sense together with --lookup
    for(int i = 1; i < argc; i++) {
        if(strcmp(argv[i], "--force") == 0) {
            force = 1;
            downloads_only = 1;
        } else if(strcmp(argv[i], "--base-url") == 0 && i + 1 < argc) {
            base_url = argv[++i];
            downloads_only = 1;
        } else if(strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            folder = argv[++i];
        } else if(strcmp(argv[i], "--lookup") == 0 && i + 1 < argc && !address) {
            address = argv[++i];
        } else {
            print_usage(stderr, argv[0]);
            return 2;
        }
    }
    if(address && downloads_only) {
        print_usage(stderr, argv[0]);
        return 2;
    }
    if(folder && change_folder(folder) != 0) {
        perror(folder);
        return 2;
    }
    if(address) {
        return lookup(address);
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
        if(!force && is_unchanged(curl, url, registries[i].filename)) {
            (void)printf("%s is already up to date.\n", registries[i].filename);
            current++;
            continue;
        }
        (void)printf("Downloading %s...\n", url);
        (void)fflush(stdout);
        failed += download_file(curl, url, registries[i].filename, &max_attempts);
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
