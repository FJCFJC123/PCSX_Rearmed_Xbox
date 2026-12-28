/* V10 only. Private to xbox_profile.c. No dynamic allocation or file writes
 * while recording. Hardware callbacks already have the returned value. */
#ifndef XBOX_COMBINED_H
#define XBOX_COMBINED_H

#define TAG_CAPACITY 4096
#define READ_RUN 12
struct tag_event {
    unsigned pc, hash, opcode, address;
    unsigned short slot, flags;
    unsigned after;
};
struct hw_event {
    unsigned dispatch, ra, op, addr, value, cycle, next;
};
struct hw_row {
    /* Two bits per width. Keep the full address, event order and sample count.
     * Saves 52,800 bytes across 600 vblanks without unaligned word loads. */
    unsigned later, widths[2];
    struct hw_event reads[READ_RUN * 2];
};
static struct tag_event tags[TAG_CAPACITY];
static struct hw_row reads[XP_CAPACITY];
static struct hw_event scratch[READ_RUN];
static unsigned scratch_widths;
static unsigned tags_used, rng, candidates, filling, nodes, pools;
static xp_ticks build_start, build_ticks;
unsigned xp_sample_at;
unsigned xp_small_pool = 1;
#ifdef XP_GENERAL
unsigned xp_run_mode = 2;
#endif
/* The event counters add seven words to each of the 600 vblank rows. */
#ifdef XP_PMC
#define COMBINED_LIMIT (896 * 1024 + XP_CAPACITY * 7 * sizeof(unsigned))
#else
#define COMBINED_LIMIT (896 * 1024)
#endif
typedef char combined_memory_limit[(sizeof(frames)+sizeof(attempts)+sizeof(tags)+
    sizeof(reads)+sizeof(scratch)+sizeof(scratch_widths) <= COMBINED_LIMIT) ? 1 : -1];

/* Grow to 1024 total, then allocate the usual 1024 nodes per pool.
 * Every pool is still initialized, linked and freed by Lightning. */
unsigned xp_pool_size(unsigned index)
{
    unsigned count = !xp_small_pool || index >= 3 ? 1024 : index == 2 ? 512 : 256;
    if (xp_recording && stack[depth] == XP_compile) {
        nodes += count;
        ++pools;
    }
    return count;
}

void xp_tag(unsigned pc, unsigned hash, unsigned slot, unsigned opcode,
            unsigned address, unsigned mode, int request, int prior)
{
    struct tag_event *t;
    ++xp_events.jit_tags;
    if (tags_used >= TAG_CAPACITY) { ++xp_events.tag_omitted; return; }
    t = &tags[tags_used++];
    t->pc = pc; t->hash = hash; t->slot = (unsigned short)slot;
    t->opcode = opcode; t->address = address;
    t->flags = (unsigned short)(mode | (request ? 16 : 0) | (prior ? 32 : 0));
    /* Number completed in this vblank before this access was classified. */
    t->after = xp_events.blocks + xp_events.compile_fail;
}

static unsigned sample_random(void)
{
    rng = rng * 1664525u + 1013904223u;
    return rng >> 16;
}
static void reset_reads(void)
{
    xp_events.pool_mode = xp_small_pool ? 256 : 1024;
#ifdef XP_GENERAL
    xp_events.run_mode = xp_run_mode;
#endif
    reads[xp_done].later = 0;
    filling = candidates = 0;
    xp_sample_at = 1;
}
/* Always keep the first run. Reservoir-sample one more complete run from
 * irregularly spaced candidates so a short loop cannot own every phase.
 * Never compare callbacks across a skipped range or a vblank boundary. */
void xp_sample_read(unsigned dispatch, unsigned ra, unsigned op, unsigned addr,
                    unsigned width, unsigned val, unsigned cycle, unsigned next)
{
    struct hw_row *r = &reads[xp_done];
    unsigned ordinal = xp_events.hw_reads;
    struct hw_event *s = ordinal <= READ_RUN ? &r->reads[filling] : &scratch[filling];
    s->dispatch = dispatch; s->ra = ra; s->op = op; s->addr = addr;
    {
        unsigned *bits = ordinal <= READ_RUN ? r->widths : &scratch_widths;
        if (!filling) *bits = 0;
        *bits |= (width / 8 - 1) << (2 * filling);
    }
    s->value = val; s->cycle = cycle; s->next = next;
    if (++filling != READ_RUN) return;
    filling = 0;
    if (ordinal == READ_RUN) {
        xp_sample_at = ordinal + 1 + (sample_random() & 127);
        return;
    }
    if (sample_random() * ++candidates < 65536u) {
        memcpy(r->reads + READ_RUN, scratch, sizeof(scratch));
        r->widths[1] = scratch_widths;
        r->later = ordinal + 1 - READ_RUN;
    }
    xp_sample_at = ordinal + 257 + (sample_random() & 511);
}

/* Each section is an independent CSV field. Check space before writing the
 * next separator too, even if the previous field ended at the buffer edge. */
static int separator(char c)
{
    if (used > sizeof(buffer) - 96 && !flush_buffer()) return 0;
    buffer[used++] = c;
    return 1;
}
static int dump_combined(const struct frame *f, unsigned index,
                         unsigned first, unsigned end, unsigned *tag_cursor)
{
    unsigned i, n = f->events.jit_tags - f->events.tag_omitted;
    const struct hw_row *r = &reads[index];
    if (*tag_cursor + n > tags_used) return io_failed(2, "TAG", 0);
    if (!separator(',')) return 0;
    for (i = first; i < end; ++i) {
        const struct jit_attempt *a = &attempts[i];
        unsigned us = (unsigned)((a->build * f->wall_us + f->sample_ticks / 2) / f->sample_ticks);
        if (i != first && !separator('|')) return 0;
        hex_field(us, 8); hex_field(a->nodes, 8); hex_field(a->pools, 8);
    }
    if (!separator(',')) return 0;
    for (i = 0; i < n; ++i) {
        const struct tag_event *t = &tags[(*tag_cursor)++];
        if (i && !separator('|')) return 0;
        hex_field(t->pc, 8); hex_field(t->hash, 8); hex_field(t->slot, 4);
        hex_field(t->opcode, 8); hex_field(t->address, 8);
        hex_field(t->flags, 2); hex_field(t->after, 8);
    }
    if (!separator(',')) return 0;
    n = f->events.hw_reads < READ_RUN ? f->events.hw_reads : READ_RUN;
    if (r->later) n += READ_RUN;
    for (i = 0; i < n; ++i) {
        const struct hw_event *h = &r->reads[i];
        if (i && !separator('|')) return 0;
        hex_field(i < READ_RUN ? i + 1 : r->later + i - READ_RUN, 8);
        hex_field(h->dispatch, 8); hex_field(h->ra, 8); hex_field(h->op, 8);
        hex_field(h->addr, 8); hex_field(8 + 8 * ((r->widths[i / READ_RUN] >> (2 * (i % READ_RUN))) & 3), 2); hex_field(h->value, 8);
        hex_field(h->cycle, 8); hex_field(h->next, 8);
    }
    return 1;
}
#endif
