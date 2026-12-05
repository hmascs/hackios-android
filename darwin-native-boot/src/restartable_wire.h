// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef GUEST_RESTARTABLE_WIRE_H
#define GUEST_RESTARTABLE_WIRE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Inline MIG body on little-endian AArch64: header, NDR, count, entries. */
enum { RR_PREFIX = 36, RR_ENTRY = 16, RR_LIMIT = 64, RR_MAX_OFFSET = 4096 };
struct rr_entry { uint64_t start; uint16_t length, recovery; };
struct rr_table { uint32_t count; struct rr_entry entries[RR_LIMIT]; };

static inline bool rr_decode(const unsigned char *msg, size_t bytes, struct rr_table *out) {
    if (bytes < RR_PREFIX || bytes > RR_PREFIX + RR_ENTRY * RR_LIMIT ||
        (bytes - RR_PREFIX) % RR_ENTRY) return false;
    uint32_t count;
    memcpy(&count, msg + 32, sizeof count);
    if (!count || count != (bytes - RR_PREFIX) / RR_ENTRY) return false;
    struct rr_table table = { .count = count };
    for (uint32_t i = 0; i < count; ++i) {
        const unsigned char *wire = msg + RR_PREFIX + i * RR_ENTRY;
        struct rr_entry entry;
        uint32_t flags;
        memcpy(&entry.start, wire, 8);
        memcpy(&entry.length, wire + 8, 2);
        memcpy(&entry.recovery, wire + 10, 2);
        memcpy(&flags, wire + 12, 4);
        if (flags || entry.length > RR_MAX_OFFSET || entry.recovery > RR_MAX_OFFSET ||
            entry.start > UINT64_MAX - entry.length || entry.start > UINT64_MAX - entry.recovery)
            return false;
        uint32_t pos = i;
        while (pos && table.entries[pos - 1].start > entry.start) {
            table.entries[pos] = table.entries[pos - 1];
            --pos;
        }
        table.entries[pos] = entry;
    }
    for (uint32_t i = 1; i < count; ++i)
        if (table.entries[i - 1].start + table.entries[i - 1].length > table.entries[i].start)
            return false;
    *out = table;
    return true;
}

/* Only an interrupted PC strictly inside the range needs redirection. */
static inline bool rr_recovery_pc(const struct rr_table *table, uint64_t pc, uint64_t *resume) {
    for (uint32_t i = 0; i < table->count; ++i) {
        const struct rr_entry *entry = &table->entries[i];
        if (pc <= entry->start) break;
        if (pc - entry->start < entry->length) {
            *resume = entry->start + entry->recovery;
            return true;
        }
    }
    return false;
}
#endif
