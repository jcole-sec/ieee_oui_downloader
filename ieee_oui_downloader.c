#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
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

#define VERSION "1.5.0"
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

// An assigned block. The texts are offsets into owner_text, which moves as it grows.
struct Owner {
    char prefix[MAC_DIGITS + 1];
    size_t position; // in the files, to keep that order for owners of the same block
    size_t registry;
    size_t name;
    size_t address;
};

static struct Owner *owners = NULL;
static size_t owner_count = 0;
static char *owner_text = NULL;
static size_t owner_text_length = 0;

static int compare_owners(const void *a, const void *b) {
    const struct Owner *first = a;
    const struct Owner *second = b;
    int order = strcmp(first->prefix, second->prefix);
    return order != 0 ? order : (first->position > second->position) - (first->position < second->position);
}

// Make room for one more item in an array that doubles in size. Returns 0 if there
// is not enough memory.
static int make_room(void **items, size_t *capacity, size_t needed, size_t item_size) {
    if(needed <= *capacity) {
        return 1;
    }
    size_t larger = *capacity ? *capacity : 65536;
    while(larger < needed) {
        larger *= 2;
    }
    void *moved = realloc(*items, larger * item_size);
    if(!moved) {
        (void)fprintf(stderr, "Not enough memory\n");
        return 0;
    }
    *items = moved;
    *capacity = larger;
    return 1;
}

static size_t add_text(const char *text) {
    size_t start = owner_text_length;
    size_t size = strlen(text) + 1;
    memcpy(owner_text + start, text, size);
    owner_text_length += size;
    return start;
}

// Read all downloaded files into memory. Returns 0 on success.
static int load_owners(void) {
    size_t owner_capacity = 0;
    size_t text_capacity = 0;
    char fields[COLUMNS][512];
    // A missing file could hide the real owner, so all of them are required
    for(size_t i = 0; i < sizeof(registries) / sizeof(registries[0]); i++) {
        const char *filename = registries[i].filename;
        if(!is_registry_csv(filename)) {
            (void)fprintf(stderr, "%s: missing or damaged. Run the program without --lookup to download it.\n",
                          filename);
            return 1;
        }
        FILE *file = fopen(filename, "rb");
        if(!file) {
            perror(filename);
            return 1;
        }
        while(read_record(file, fields)) {
            if(strlen(fields[1]) != (size_t)registries[i].digits) {
                continue; // the header
            }
            if(!make_room((void **)&owners, &owner_capacity, owner_count + 1, sizeof(*owners)) ||
               !make_room((void **)&owner_text, &text_capacity, owner_text_length + sizeof(fields), 1)) {
                (void)fclose(file);
                return 1;
            }
            struct Owner *owner = &owners[owner_count];
            (void)strcpy(owner->prefix, fields[1]);
            owner->position = owner_count++;
            owner->registry = add_text(fields[0]);
            owner->name = add_text(fields[2]);
            owner->address = add_text(fields[3]);
        }
        int read_failed = ferror(file);
        (void)fclose(file);
        if(read_failed) {
            (void)fprintf(stderr, "%s: could not read the file\n", filename);
            return 1;
        }
    }
    qsort(owners, owner_count, sizeof(*owners), compare_owners);
    return 0;
}

// How --lookup prints its results
enum Format { TEXT, CSV, JSON };
static enum Format format = TEXT;
static size_t printed_rows = 0; // in the CSV and JSON formats

// The length of the UTF-8 character at the start of the text, or 0 if it is not valid
static size_t character_length(const char *text) {
    const unsigned char *bytes = (const unsigned char *)text;
    size_t length;
    if(bytes[0] < 0x80) {
        return 1;
    }
    if(bytes[0] >= 0xc2 && bytes[0] <= 0xdf) {
        length = 2;
    } else if(bytes[0] >= 0xe0 && bytes[0] <= 0xef) {
        length = 3;
    } else if(bytes[0] >= 0xf0 && bytes[0] <= 0xf4) {
        length = 4;
    } else {
        return 0;
    }
    for(size_t i = 1; i < length; i++) {
        if((bytes[i] & 0xc0) != 0x80) {
            return 0; // also at the end of the text
        }
    }
    // Longer forms than needed, surrogates and values above the last character
    if((bytes[0] == 0xe0 && bytes[1] < 0xa0) || (bytes[0] == 0xed && bytes[1] > 0x9f) ||
       (bytes[0] == 0xf0 && bytes[1] < 0x90) || (bytes[0] == 0xf4 && bytes[1] > 0x8f)) {
        return 0;
    }
    return length;
}

// Print a value in quotes. Control characters become spaces, and bytes that are not
// UTF-8 the replacement character, so every program can read the result.
static void print_quoted(const char *text) {
    (void)putchar('"');
    while(*text) {
        size_t length = character_length(text);
        if(length == 0) {
            (void)fputs("\xef\xbf\xbd", stdout);
            text++;
            continue;
        }
        if(*text == '"') {
            (void)putchar(format == CSV ? '"' : '\\');
        } else if(*text == '\\' && format == JSON) {
            (void)putchar('\\');
        }
        if((unsigned char)*text < 0x20 || *text == 0x7f) {
            (void)putchar(' ');
        } else {
            (void)fwrite(text, 1, length, stdout);
        }
        text += length;
    }
    (void)putchar('"');
}

// Write the digits of a block as 28:6F:B9
static void format_block(const char *prefix, char block[MAC_DIGITS * 2]) {
    size_t length = 0;
    for(size_t i = 0; prefix[i]; i++) {
        if(i > 0 && i % 2 == 0) {
            block[length++] = ':';
        }
        block[length++] = prefix[i];
    }
    block[length] = '\0';
}

// Whether the entered digits are too few to tell the owner, because the block is
// divided into smaller ones
static int is_divided(const struct Owner *owner, int entered_digits) {
    return entered_digits < 9 && strcmp(owner_text + owner->name, "IEEE Registration Authority") == 0;
}

// Print a result in the CSV or JSON format. There is no owner if none was found.
static void print_row(const char *entered, const char *status, const struct Owner *owner) {
    static const char *const names[] = {"entered", "status", "block", "bits", "registry", "owner", "address"};
    char block[MAC_DIGITS * 2] = "";
    char bits[16] = "";
    const char *values[] = {entered, status, block, bits, "", "", ""};
    if(owner) {
        format_block(owner->prefix, block);
        (void)snprintf(bits, sizeof(bits), "%d", (int)strlen(owner->prefix) * 4);
        values[4] = owner_text + owner->registry;
        values[5] = owner_text + owner->name;
        values[6] = owner_text + owner->address;
    }
    if(format == JSON) {
        (void)printf("%s\n  {", printed_rows > 0 ? "," : "");
    }
    for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if(i > 0) {
            (void)printf(format == CSV ? "," : ", ");
        }
        if(format == JSON) {
            (void)printf("\"%s\": ", names[i]);
        }
        if(values[i] == bits && bits[0]) {
            (void)printf("%s", bits);
        } else if(values[i][0] || i == 0) {
            print_quoted(values[i]);
        } else if(format == JSON) {
            (void)printf("null");
        }
    }
    (void)printf(format == CSV ? "\n" : "}");
    printed_rows++;
}

static void print_owner(const struct Owner *owner, int entered_digits) {
    const char *name = owner_text + owner->name;
    const char *address = owner_text + owner->address;
    char block[MAC_DIGITS * 2];
    format_block(owner->prefix, block);
    (void)printf("%s\n  Block:   %s (%s, %d bits)\n", name, block, owner_text + owner->registry,
                 (int)strlen(owner->prefix) * 4);
    if(address[0]) {
        (void)printf("  Address: %s\n", address);
    }
    if(is_divided(owner, entered_digits)) {
        (void)printf("  This block is divided into smaller ones. Enter the full address to find the owner.\n");
    }
}

// Print an empty line between the results of several addresses
static void separate_results(void) {
    static int first = 1;
    if(!first) {
        (void)printf("\n");
    }
    first = 0;
}

// Print every owner of the block with this prefix, below the heading if there is one.
// Returns how many there are.
static int print_owners(const char *prefix, int entered_digits, const char *entered, const char *heading) {
    // Find the first owner that does not sort before the prefix
    size_t low = 0;
    size_t high = owner_count;
    while(low < high) {
        size_t middle = low + (high - low) / 2;
        if(strcmp(owners[middle].prefix, prefix) < 0) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    int found = 0;
    for(; low < owner_count && strcmp(owners[low].prefix, prefix) == 0; low++) {
        found++;
        if(format != TEXT) {
            print_row(entered, is_divided(&owners[low], entered_digits) ? "divided" : "found", &owners[low]);
            continue;
        }
        if(found == 1 && heading) {
            separate_results();
            (void)printf("%s\n", heading);
        }
        print_owner(&owners[low], entered_digits);
    }
    return found;
}

// Show who a MAC address is registered to. The heading is printed above the owner.
// Returns 0 if it was found, 1 if not and 2 on an error, like grep.
static int lookup(const char *text, const char *heading) {
    static const int lengths[] = {9, 7, 6}; // small blocks lie inside larger ones
    static const char hex[] = "0123456789ABCDEF";
    char digits[MAC_DIGITS + 1];
    int count = parse_mac(text, digits);
    if(count == 0) {
        (void)fprintf(stderr, "Not a MAC address, or shorter than %d digits: %s\n", MIN_DIGITS, text);
        if(format != TEXT) {
            print_row(text, "invalid", NULL);
        }
        return 2;
    }

    // The last two bits of the first byte mark group and locally administered addresses
    unsigned int flags = (unsigned int)(strchr(hex, digits[1]) - hex);
    for(;;) {
        for(size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
            char prefix[MAC_DIGITS + 1];
            if(count < lengths[i]) {
                continue;
            }
            (void)snprintf(prefix, sizeof(prefix), "%.*s", lengths[i], digits);
            if(print_owners(prefix, count, text, heading) > 0) {
                return 0;
            }
        }
        if((flags & 1U) == 0) {
            break;
        }
        // Group addresses belong to the owner of the same address without the group bit
        flags &= ~1U;
        digits[1] = hex[flags];
    }

    if(format != TEXT) {
        print_row(text, flags & 2U ? "locally administered" : "not registered", NULL);
        return 1;
    }
    if(heading) {
        separate_results();
    }
    if(flags & 2U) {
        (void)printf("%s is not registered. It is a locally administered address, such as a randomized one.\n", text);
    } else {
        (void)printf("%s is not registered.\n", text);
    }
    return 1;
}

// Look up one of several addresses. The result only ever gets worse.
static void lookup_next(const char *text, int *result) {
    int status = lookup(text, text);
    if(status > *result) {
        *result = status;
    }
}

// Look up the addresses on standard input, one per line
static void lookup_lines(int *result) {
    char line[256];
    size_t length = 0;
    int c;
    do {
        c = getchar();
        if(c != '\n' && c != EOF) {
            if(c < 0x20 || c == 0x7f) {
                c = ' ';
            }
            if(length < sizeof(line) - 1) {
                if(length > 0 || c != ' ') { // skip leading spaces
                    line[length++] = (char)c;
                }
            } else if(c != ' ') {
                // Too long. The dots mark the cut and make sure that it is not a valid address.
                (void)strcpy(line + sizeof(line) - 4, "...");
            }
            continue;
        }
        while(length > 0 && line[length - 1] == ' ') {
            length--;
        }
        line[length] = '\0';
        if(length > 0) {
            lookup_next(line, result);
        }
        length = 0;
    } while(c != EOF);
    if(ferror(stdin)) {
        perror("Standard input");
        *result = 2;
    }
}

// Look up all given addresses, where "-" stands for those on standard input
static int lookup_all(char *addresses[], int count) {
    int result = 0;
    if(load_owners() != 0) {
        free(owners);
        free(owner_text);
        return 2;
    }
    if(format == CSV) {
        (void)printf("entered,status,block,bits,registry,owner,address\n");
    } else if(format == JSON) {
        (void)printf("[");
    }
    if(count == 1 && strcmp(addresses[0], "-") != 0) {
        result = lookup(addresses[0], NULL);
    } else {
        for(int i = 0; i < count; i++) {
            if(strcmp(addresses[i], "-") == 0) {
                lookup_lines(&result);
            } else {
                lookup_next(addresses[i], &result);
            }
        }
    }
    if(format == JSON) {
        (void)printf("%s]\n", printed_rows > 0 ? "\n" : "");
    }
    free(owners);
    free(owner_text);
    // An incomplete file must not look like a result
    if(fflush(stdout) != 0 || ferror(stdout)) {
        perror("Standard output");
        return 2;
    }
    return result;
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
                  "       %s [--dir FOLDER] [--format FORMAT] --lookup MAC...\n"
                  "       %s --help | --version\n",
                  program, program, program);
}

static void print_help(const char *program) {
    print_usage(stdout, program);
    (void)printf("\n"
                 "Downloads the IEEE registries of MAC address blocks, or shows who a MAC address\n"
                 "is registered to.\n"
                 "\n"
                 "  --dir FOLDER     keep the files in this folder instead of the current one\n"
                 "  --force          download files again that have not changed\n"
                 "  --base-url URL   download from a mirror (default: " DEFAULT_BASE_URL ")\n"
                 "  --lookup MAC...  show the owners of addresses, using the downloaded files\n"
                 "                   (- reads addresses from standard input, one per line)\n"
                 "  --format FORMAT  print the owners as text (default), csv or json\n"
                 "  --help           show this help\n"
                 "  --version        show the version\n");
}

int main(int argc, char *argv[]) {
    const char *folder = NULL;
    char **addresses = NULL;
    int address_count = 0;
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
    const char *format_name = NULL;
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
        } else if(strcmp(argv[i], "--format") == 0 && i + 1 < argc) {
            format_name = argv[++i];
        } else if(strcmp(argv[i], "--lookup") == 0 && !addresses) {
            // All arguments up to the next option are addresses
            addresses = &argv[i + 1];
            while(i + 1 < argc && strncmp(argv[i + 1], "--", 2) != 0) {
                address_count++;
                i++;
            }
        } else {
            print_usage(stderr, argv[0]);
            return 2;
        }
    }
    int known_format = 1;
    if(format_name) {
        if(strcmp(format_name, "csv") == 0) {
            format = CSV;
        } else if(strcmp(format_name, "json") == 0) {
            format = JSON;
        } else {
            known_format = strcmp(format_name, "text") == 0;
        }
    }
    if((addresses && (address_count == 0 || downloads_only)) || (format_name && !addresses) || !known_format) {
        print_usage(stderr, argv[0]);
        return 2;
    }
    if(folder && change_folder(folder) != 0) {
        perror(folder);
        return 2;
    }
    if(addresses) {
        return lookup_all(addresses, address_count);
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
