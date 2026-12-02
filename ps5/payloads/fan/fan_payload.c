/*
 * ps5lm-fan: PS5LM's fan target keeper, as a payload.
 *
 * The fan's closed loop lives in the southbridge controller and works to a
 * target temperature: byte 5 of the 28-byte autoservo object /dev/icc_fan
 * exchanges (GET 0xC01C8F08 reads it, SET 0xC01C8F07 writes it back whole).
 * The firmware resets the target to the factory profile at every app start
 * and mode change, so a set target only sticks while something re-applies
 * it. The title probes the device itself first; this payload runs when the
 * title may not touch it (the usual case -- the title may not even read the
 * temperature sensors, which is what ps5-exporter is for).
 *
 * It shares the title's contract, with no code shared:
 *   - the setting is one file, fan-target.txt in PS5LM's data folder,
 *     holding one integer Celsius; absent means automatic;
 *   - the clamp is [60, the factory target]: the kernel forwards the byte
 *     unchecked, so the payload re-checks every value itself and never
 *     writes above the factory target it read back;
 *   - every write is GET fresh -> change byte 5 only -> SET the whole
 *     object -> GET again to verify;
 *   - when the setting goes away after one was applied, the factory target
 *     is written back once.
 *
 * The factory target is the first read-back with no setting in effect:
 * this payload is only ever started just after the app started, when the
 * firmware has reset the target to the factory profile, and the payload is
 * the only writer. It is also kept in fan-factory.txt next to the setting,
 * so a payload restarted mid-session does not mistake an applied custom
 * target for the factory one.
 *
 * Status is served on 127.0.0.1:9107 (the exporter is on 9100): any request
 * gets one JSON line -- factory, current, custom, applied, failures. The
 * title polls it to mirror the state and to know the payload is alive;
 * a second copy of this payload exits when it cannot have the port.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define FAN_IOCTL_GET 0xC01C8F08
#define FAN_IOCTL_SET 0xC01C8F07
#define FAN_OBJECT_SIZE 28
#define FAN_TARGET_OFFSET 5
#define FAN_TARGET_FLOOR_C 60
#define STATUS_PORT 9107
#define CYCLE_SECONDS 15
#define MAX_WRITE_FAILURES 3

static const char *DEVICE = "/dev/icc_fan";
static const char *SETTING_NAME = "fan-target.txt";
static const char *FACTORY_NAME = "fan-factory.txt";

/* The mirrored state, also what the status port reports. */
static int  g_factory = -1;   /* the factory target, once known */
static int  g_current = -1;   /* the target in effect at the last read-back */
static int  g_custom = -1;    /* the setting being enforced, -1 = automatic */
static bool g_applied = false;
static int  g_failures = 0;   /* consecutive failed enforcement writes */
static bool g_stopped = false; /* writes stopped after MAX_WRITE_FAILURES */

/* ---- the data folder ---------------------------------------------------- */

/* PS5LM's data folder as a payload sees it: /data/PS5LM with full storage,
 * else the title's own storage under the sandbox mount. Returns false when
 * neither is there (yet). */
static bool find_data_dir(char *out, size_t cap) {
    struct stat st;
    if (stat("/data/PS5LM", &st) == 0 && S_ISDIR(st.st_mode)) {
        snprintf(out, cap, "%s", "/data/PS5LM");
        return true;
    }
    DIR *dir = opendir("/mnt/sandbox");
    if (!dir) {
        return false;
    }
    struct dirent *e;
    bool found = false;
    while ((e = readdir(dir)) != NULL) {
        if (e->d_name[0] == '.') {
            continue;
        }
        char path[512];
        snprintf(path, sizeof(path), "/mnt/sandbox/%s/download0/PS5LM", e->d_name);
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            snprintf(out, cap, "%s", path);
            found = true;
            break;
        }
    }
    closedir(dir);
    return found;
}

/* One integer and nothing else, the title's parse: surrounding whitespace
 * is fine, anything more is not a value. */
static bool parse_value(const char *text, int *out) {
    const char *p = text;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        ++p;
    }
    bool negative = false;
    if (*p == '-' || *p == '+') {
        negative = *p == '-';
        ++p;
    }
    long value = 0;
    int digits = 0;
    while (*p >= '0' && *p <= '9') {
        value = value * 10 + (*p - '0');
        ++digits;
        ++p;
        if (digits > 6) {
            return false;
        }
    }
    if (digits == 0) {
        return false;
    }
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        ++p;
    }
    if (*p != '\0') {
        return false;
    }
    *out = (int) (negative ? -value : value);
    return true;
}

static bool read_file_int(const char *dir, const char *name, int *out) {
    char path[640];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "r");
    if (!f) {
        return false;
    }
    char buf[64];
    const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return parse_value(buf, out);
}

static void write_file_int(const char *dir, const char *name, int value) {
    char path[640];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "%d\n", value);
        fclose(f);
    }
}

/* ---- the device ---------------------------------------------------------- */

static bool device_read(int *current) {
    const int fd = open(DEVICE, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    uint8_t obj[FAN_OBJECT_SIZE] = {0};
    const bool ok = ioctl(fd, FAN_IOCTL_GET, obj) == 0;
    close(fd);
    if (ok) {
        *current = obj[FAN_TARGET_OFFSET];
    }
    return ok;
}

/* Fresh GET, change byte 5 only, SET whole, GET to verify.
 * 0 when the target is in effect afterwards (or already was);
 * 1 read, 2 write, 3 verify. */
static int device_apply(int want, int *current) {
    const int fd = open(DEVICE, O_RDONLY);
    if (fd < 0) {
        return 1;
    }
    uint8_t obj[FAN_OBJECT_SIZE] = {0};
    if (ioctl(fd, FAN_IOCTL_GET, obj) != 0) {
        close(fd);
        return 1;
    }
    *current = obj[FAN_TARGET_OFFSET];
    if (*current == want) {
        close(fd);
        return 0;
    }
    obj[FAN_TARGET_OFFSET] = (uint8_t) want;
    if (ioctl(fd, FAN_IOCTL_SET, obj) != 0) {
        close(fd);
        return 2;
    }
    uint8_t back[FAN_OBJECT_SIZE] = {0};
    if (ioctl(fd, FAN_IOCTL_GET, back) != 0) {
        close(fd);
        return 3;
    }
    close(fd);
    *current = back[FAN_TARGET_OFFSET];
    return *current == want ? 0 : 3;
}

/* ---- one enforcement cycle ------------------------------------------------- */

static void cycle(void) {
    char dir[512];
    const bool have_dir = find_data_dir(dir, sizeof(dir));

    int want = -1;
    const bool has_custom = have_dir && read_file_int(dir, SETTING_NAME, &want);

    int cur = -1;
    if (!device_read(&cur)) {
        return; /* the device will not answer; try again next cycle */
    }
    g_current = cur;

    if (g_factory < 0 && have_dir) {
        int recorded = -1;
        if (read_file_int(dir, FACTORY_NAME, &recorded) && recorded > 0) {
            g_factory = recorded;
        } else if (!has_custom) {
            /* Nothing has written the target (only this payload does, and
             * only for a setting): the read-back is the factory target. */
            g_factory = cur;
            write_file_int(dir, FACTORY_NAME, cur);
        }
    }

    if (has_custom && g_factory > 0) {
        /* The clamp, re-checked here: the file is user-writable. */
        int clamped = want;
        if (clamped < FAN_TARGET_FLOOR_C) {
            clamped = FAN_TARGET_FLOOR_C;
        }
        if (clamped > g_factory) {
            clamped = g_factory;
        }
        if (g_custom != clamped) {
            g_custom = clamped;
            g_failures = 0;
            g_stopped = false; /* a new setting retries writes */
        }
        if (!g_stopped) {
            int after = -1;
            const int rc = device_apply(clamped, &after);
            if (after >= 0) {
                g_current = after;
            }
            if (rc == 0) {
                g_applied = true;
                g_failures = 0;
            } else if (++g_failures >= MAX_WRITE_FAILURES) {
                g_stopped = true;
                g_applied = false;
            } else {
                g_applied = false;
            }
        } else {
            g_applied = cur == clamped;
        }
        return;
    }

    /* Automatic. If a setting we applied went away, put the factory target
     * back once; the firmware would do it at the next mode change anyway. */
    if (g_applied && g_factory > 0) {
        int after = -1;
        if (device_apply(g_factory, &after) == 0) {
            g_current = after;
        }
    }
    g_custom = -1;
    g_applied = false;
    g_failures = 0;
    g_stopped = false;
}

/* ---- the status port ------------------------------------------------------- */

static int status_open(void) {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    const int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(STATUS_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *) &addr, sizeof(addr)) != 0 || listen(fd, 4) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Waits up to one second for a status request and answers it; the wait is
 * the main loop's tick. */
static void status_serve_tick(int listen_fd) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(listen_fd, &set);
    struct timeval tv;
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    if (select(listen_fd + 1, &set, NULL, NULL, &tv) <= 0) {
        return;
    }
    const int c = accept(listen_fd, NULL, NULL);
    if (c < 0) {
        return;
    }
    char drain[256];
    (void) recv(c, drain, sizeof(drain), 0); /* the request itself is not read */
    char body[192];
    const int n = snprintf(body, sizeof(body),
                           "{\"factory\":%d,\"current\":%d,\"custom\":%d,\"applied\":%s,\"failures\":%d}",
                           g_factory, g_current, g_custom, g_applied ? "true" : "false", g_failures);
    char head[128];
    const int h = snprintf(head, sizeof(head),
                           "HTTP/1.0 200 OK\r\nContent-Type: application/json\r\nContent-Length: %d\r\n\r\n", n);
    (void) send(c, head, (size_t) h, 0);
    (void) send(c, body, (size_t) n, 0);
    close(c);
}

int main(void) {
    const int listen_fd = status_open();
    if (listen_fd < 0) {
        /* Another copy owns the port, and with it the job. */
        return 0;
    }
    printf("ps5lm-fan: keeping the fan target from fan-target.txt, status on 127.0.0.1:%d\n", STATUS_PORT);
    fflush(stdout);
    for (;;) {
        cycle();
        for (int i = 0; i < CYCLE_SECONDS; ++i) {
            status_serve_tick(listen_fd);
        }
    }
}
