/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Protocol: RFC 1350, 2347, 2348 and 7440, and linux-msm/tqftpserv (BSD-3-Clause, used as documentation) for the options timeoutms, rsize
 * (how many bytes to read) and seek (from where). The requests are untrusted: every string and number is bounds checked. */
#include "ModemFiles.h"
#ifdef KERNEL
#include <IOKit/IOLib.h>
uint8_t *modem_files_memory(uint32_t bytes) {return (uint8_t *)IOMallocData(bytes);}
static void drop(void *p, uint32_t bytes) {IOFreeData(p, bytes);}
#else
#include <stdio.h>
#include <stdlib.h>
uint8_t *modem_files_memory(uint32_t bytes) {return (uint8_t *)malloc(bytes);}
static void drop(void *p, uint32_t bytes) {(void)bytes; free(p);}
#endif
#include <string.h>

enum {READ = 1, WRITE = 2, DATA = 3, ACK = 4, ERROR = 5, OPTIONS = 6};
enum {NOT_FOUND = 1, NO_ACCESS = 2, NO_ROOM = 3, BAD_OPERATION = 4, BAD_OPTIONS = 8};
enum {BLOCK, TIMEOUT, TOTAL, WINDOW, LENGTH, SEEK, KNOWN};
static const char *const option_name[KNOWN] = {"blksize", "timeoutms", "tsize", "wsize", "rsize", "seek"};   /* tqftpserv's order */

void modem_files_free(ModemBytes *file)
{
    if (file->data) drop(file->data, file->bytes);
    file->data = 0;
    file->bytes = 0;
}

static uint32_t word(const uint8_t *p) {return (uint32_t)p[0] << 8 | p[1];}
static int same(const char *a, const char *b)   /* without case */
{
    for (;; ++a, ++b) {
        const char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a, y = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y) return 0;
        if (!x) return 1;
    }
}
static int climbs(const char *name)   /* has ".." in it (the kernel has no strstr) */
{
    for (; *name; ++name) if (name[0] == '.' && name[1] == '.') return 1;
    return 0;
}
static void copy_name(char *to, const char *from) {memcpy(to, from, strlen(from) + 1);}   /* both hold MODEM_FILES_NAME */

static void refuse(ModemFiles *f, uint32_t port, uint32_t node, uint32_t peer, uint8_t code, const char *why)
{
    uint8_t out[48] = {0, ERROR, 0, code};
    const uint32_t n = (uint32_t)strlen(why) + 1u;
    memcpy(out + 4, why, n);
    f->send(f->context, port, node, peer, out, 4u + n);
}
static void acknowledge(ModemFiles *f, const ModemTransfer *t, uint32_t block)
{
    const uint8_t out[4] = {0, ACK, (uint8_t)(block >> 8), (uint8_t)block};
    f->send(f->context, t->port, t->node, t->peer, out, 4);
}

static void finish(ModemFiles *f, ModemTransfer *t, int good)
{
    if (good) f->done++; else f->broken++;
    if (!t->writing && t->file.data) {
        modem_files_free(&f->last.file);
        f->last.file = t->file;
        copy_name(f->last.name, t->name);
        t->file.data = 0;
    }
    modem_files_free(&t->file);
    t->used = 0;
}

/* The next string of a request, null when it does not end inside it. */
static const char *string(const uint8_t *data, uint32_t length, uint32_t *at)
{
    const uint32_t from = *at;
    uint32_t i = from;
    while (i < length && data[i]) ++i;
    if (i >= length) return 0;
    *at = i + 1u;
    return (const char *)data + from;
}
static int number(const char *s, uint32_t *value)
{
    uint64_t v = 0;
    if (!*s) return 0;
    for (; *s; ++s) {
        if (*s < '0' || *s > '9') return 0;
        v = v * 10u + (uint32_t)(*s - '0');
        if (v > 0x7fffffffu) return 0;
    }
    *value = (uint32_t)v;
    return 1;
}
static uint32_t put_option(uint8_t *out, uint32_t at, const char *name, uint32_t value)
{
    const uint32_t n = (uint32_t)strlen(name) + 1u;
    char digits[11];
    unsigned k = sizeof digits;
    memcpy(out + at, name, n);
    at += n;
    digits[--k] = 0;
    do {digits[--k] = (char)('0' + value % 10u); value /= 10u;} while (value);
    memcpy(out + at, digits + k, sizeof digits - k);
    return at + (uint32_t)(sizeof digits - k);
}

/* The path in the firmware partition of a name below /readonly/, null for others. */
static const char *firmware(const char *name, char *path)
{
    static const char *const prefix[] = {"/readonly/firmware/image/", "/readonly/vendor/firmware_mnt/image/", "/readonly/firmware/"};
    for (unsigned i = 0; i < 3; ++i) {
        const size_t n = strlen(prefix[i]);
        if (strncmp(name, prefix[i], n)) continue;
        memcpy(path, "image/", 6);
        copy_name(path + 6, name + n);   /* shorter than the prefix taken off */
        return path;
    }
    return 0;
}
static int kept(const ModemFiles *f, const char *name)
{
    for (unsigned i = 0; i < MODEM_FILES_KEPT; ++i) if (f->kept[i].file.data && !strcmp(f->kept[i].name, name)) return (int)i;
    return -1;
}
static int open_read(ModemFiles *f, ModemTransfer *t, uint32_t *size)
{
    char path[MODEM_FILES_NAME];
    const int k = kept(f, t->name);
    if (k >= 0) {
        const ModemBytes *from = &f->kept[k].file;
        t->file.data = modem_files_memory(from->bytes);
        if (!t->file.data) return NO_ROOM;
        t->file.bytes = from->bytes;
        memcpy(t->file.data, from->data, from->bytes);
        *size = from->bytes - 1u;   /* one byte more is kept, so that an empty file has memory */
        return 0;
    }
    if (f->last.file.data && !strcmp(f->last.name, t->name)) {
        t->file = f->last.file;
        f->last.file.data = 0;
        *size = t->file.bytes;
        return 0;
    }
    if (firmware(t->name, path) && !f->load(f->context, path, &t->file) && t->file.data) {*size = t->file.bytes; return 0;}
    f->absent++;
    for (unsigned i = 0; i < MODEM_FILES_NAMES; ++i) {
        if (!f->missing[i][0]) copy_name(f->missing[i], t->name);
        if (!strcmp(f->missing[i], t->name)) break;
    }
    return NOT_FOUND;
}
static int keep(ModemFiles *f, ModemTransfer *t)
{
    int k = kept(f, t->name);
    for (unsigned i = 0; k < 0 && i < MODEM_FILES_KEPT; ++i) if (!f->kept[i].file.data) k = (int)i;
    uint8_t *copy = k < 0 ? 0 : modem_files_memory(t->written + 1u);
    if (!copy) return -1;
    if (t->written) memcpy(copy, t->file.data, t->written);
    copy[t->written] = 0;
    modem_files_free(&f->kept[k].file);
    f->kept[k].file.data = copy;
    f->kept[k].file.bytes = t->written + 1u;
    copy_name(f->kept[k].name, t->name);
    return 0;
}

void modem_files_request(ModemFiles *f, uint32_t node, uint32_t peer, const uint8_t *data, uint32_t length)
{
    if (length < 4u || data[0] || (data[1] != READ && data[1] != WRITE)) return;
    const int writing = data[1] == WRITE;
    if (writing) f->writes++; else f->reads++;
    const uint32_t port = MODEM_FILES_PORT + (f->ports++ & 255u);
    uint32_t at = 2, value[KNOWN] = {512, 1000, 0, 1, 0, 0};
    uint8_t given[KNOWN] = {0};
    const char *name = string(data, length, &at), *mode = name ? string(data, length, &at) : 0;
    if (!mode || !same(mode, "octet")) {refuse(f, port, node, peer, BAD_OPERATION, "octet only"); return;}
    const int options = at < length;
    while (at < length) {
        const char *option = string(data, length, &at), *text = option ? string(data, length, &at) : 0;
        uint32_t v = 0;
        if (!text) {refuse(f, port, node, peer, BAD_OPTIONS, "options"); return;}
        for (unsigned i = 0; i < KNOWN; ++i) {
            if (!same(option, option_name[i])) continue;
            if (!number(text, &v)) {refuse(f, port, node, peer, BAD_OPTIONS, "options"); return;}
            value[i] = v;
            given[i] = 1;
        }
    }
    if (value[BLOCK] < 8u || !value[WINDOW]) {refuse(f, port, node, peer, BAD_OPTIONS, "options"); return;}
    if (value[BLOCK] > MODEM_FILES_BLOCK) value[BLOCK] = MODEM_FILES_BLOCK;
    if (strlen(name) >= MODEM_FILES_NAME || climbs(name) || (writing && strncmp(name, "/readwrite/", 11))) {
        refuse(f, port, node, peer, NO_ACCESS, "access violation");
        return;
    }
    ModemTransfer *t = 0;
    for (unsigned i = 0; i < MODEM_FILES_TRANSFERS; ++i) {
        ModemTransfer *c = &f->transfer[i];
        if (c->used && c->node == node && c->peer == peer) finish(f, c, 0);   /* asked again: the old one is over */
        if (!t || (t->used && (!c->used || c->touched < t->touched))) t = c;
    }
    if (t->used) finish(f, t, 0);
    memset(t, 0, sizeof *t);
    t->used = 1;
    t->writing = (uint8_t)writing;
    t->port = port; t->node = node; t->peer = peer;
    t->block = value[BLOCK]; t->window = value[WINDOW] > 0xffffu ? 0xffffu : value[WINDOW]; t->seek = value[SEEK];
    t->touched = ++f->clock;
    copy_name(t->name, name);
    uint32_t size = 0;
    int error = 0;
    if (writing) {
        const int k = given[SEEK] ? kept(f, name) : -1;   /* from a place in it: what is there stays */
        const uint32_t there = k < 0 ? 0 : f->kept[k].file.bytes - 1u;
        t->file.data = modem_files_memory(MODEM_FILES_WRITE_MOST);
        t->file.bytes = MODEM_FILES_WRITE_MOST;
        if (!t->file.data || t->seek > MODEM_FILES_WRITE_MOST) error = NO_ROOM;
        else {
            memset(t->file.data, 0, t->seek);
            if (there) memcpy(t->file.data, f->kept[k].file.data, there);
            t->written = there;
            size = value[TOTAL];
        }
    } else {
        error = open_read(f, t, &size);
        t->end = given[LENGTH] && t->seek < size && value[LENGTH] < size - t->seek ? t->seek + value[LENGTH] : size;
    }
    if (error) {
        refuse(f, port, node, peer, (uint8_t)error, error == NOT_FOUND ? "file not found" : "no room");
        modem_files_free(&t->file);
        t->used = 0;
        return;
    }
    if (!options) {
        if (writing) acknowledge(f, t, 0); else t->stop = 1;   /* the first block at once */
        return;
    }
    uint8_t out[MODEM_FILES_ANSWER] = {0, OPTIONS};
    uint32_t n = 2;
    value[TOTAL] = size;
    given[BLOCK] = given[TIMEOUT] = given[WINDOW] = 1;
    for (unsigned i = 0; i < KNOWN; ++i) if (given[i]) n = put_option(out, n, option_name[i], value[i]);
    f->send(f->context, port, node, peer, out, n);
}

int modem_files_packet(ModemFiles *f, uint32_t port, uint32_t node, uint32_t peer, const uint8_t *data, uint32_t length)
{
    ModemTransfer *t = 0;
    for (unsigned i = 0; i < MODEM_FILES_TRANSFERS; ++i) {
        ModemTransfer *c = &f->transfer[i];
        if (c->used && c->port == port && c->node == node && c->peer == peer) t = c;
    }
    if (!t) return 0;
    if (length < 4u) return 1;
    t->touched = ++f->clock;
    const uint32_t operation = word(data), number16 = word(data + 2);
    if (operation == ERROR) {finish(f, t, number16 == 9u); return 1;}   /* 9: it has all it wants */
    if (operation == ACK && !t->writing) {
        const uint32_t back = (t->next - number16) & 0xffffu;   /* blocks sent after the one it has */
        if (back > t->window || back > t->next) return 1;
        if (!back && t->last_sent) {finish(f, t, 1); return 1;}
        t->next -= back;
        if (back) t->last_sent = 0;
        t->stop = t->next + t->window;
        return 1;
    }
    if (operation != DATA || !t->writing) {
        refuse(f, t->port, t->node, t->peer, BAD_OPERATION, "not expected");
        finish(f, t, 0);
        return 1;
    }
    const uint32_t bytes = length - 4u, at = t->seek + t->next * t->block;   /* below 2 GiB: at most WRITE_MOST was taken so far */
    if (number16 != ((t->next + 1u) & 0xffffu) || bytes > t->block) {acknowledge(f, t, t->next); return 1;}   /* from there again */
    if (at > MODEM_FILES_WRITE_MOST || bytes > MODEM_FILES_WRITE_MOST - at) {
        refuse(f, t->port, t->node, t->peer, NO_ROOM, "no room");
        finish(f, t, 0);
        return 1;
    }
    memcpy(t->file.data + at, data + 4, bytes);
    if (at + bytes > t->written) t->written = at + bytes;
    t->next++;
    const int last = bytes < t->block;
    if (last && keep(f, t)) {
        refuse(f, t->port, t->node, t->peer, NO_ROOM, "no room");
        finish(f, t, 0);
        return 1;
    }
    if (last || t->next % t->window == 0) acknowledge(f, t, t->next);
    if (last) finish(f, t, 1);
    return 1;
}

uint32_t modem_files_block(ModemFiles *f, uint8_t *out, uint32_t *port, uint32_t *node, uint32_t *peer)
{
    for (unsigned i = 0; i < MODEM_FILES_TRANSFERS; ++i) {
        ModemTransfer *t = &f->transfer[i];
        if (!t->used || t->writing || t->last_sent || t->next >= t->stop) continue;
        const uint64_t at = (uint64_t)t->seek + (uint64_t)t->next * t->block;
        const uint32_t left = at < t->end ? t->end - (uint32_t)at : 0, bytes = left < t->block ? left : t->block;
        t->next++;
        out[0] = 0; out[1] = DATA; out[2] = (uint8_t)(t->next >> 8); out[3] = (uint8_t)t->next;
        if (bytes) memcpy(out + 4, t->file.data + at, bytes);
        t->last_sent = bytes < t->block;
        f->blocks++;
        f->kib += (bytes + 1023u) / 1024u;
        *port = t->port; *node = t->node; *peer = t->peer;
        return 4u + bytes;
    }
    return 0;
}

int modem_files_row(const ModemFiles *f, unsigned index, char *out, size_t cap)
{
    if (!cap) return 0;
    int n;
    if (index == 0) {
        n = snprintf(out, cap, "[modem] files read %u (absent %u) written %u, done %u broken %u, blocks %u, %u KiB; last %s", f->reads, f->absent, f->writes,
                     f->done, f->broken, f->blocks, f->kib, f->last.name);
    } else if (index == 1) {
        n = snprintf(out, cap, "[modem] files absent:");
        for (unsigned i = 0; i < MODEM_FILES_NAMES && n > 0 && (size_t)n < cap; ++i) n += snprintf(out + n, cap - (size_t)n, " %s", f->missing[i]);
    } else if (index == 2) {
        n = snprintf(out, cap, "[modem] files kept:");
        for (unsigned i = 0; i < MODEM_FILES_KEPT && n > 0 && (size_t)n < cap; ++i)
            if (f->kept[i].file.data) n += snprintf(out + n, cap - (size_t)n, " %s %u", f->kept[i].name, f->kept[i].file.bytes - 1u);
    } else {
        return 0;
    }
    return n < 0 ? 0 : (size_t)n < cap ? n : (int)cap - 1;
}
