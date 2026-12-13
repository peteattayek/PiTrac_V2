// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
// pi_link_test.c -- the UNCHANGED src/pi_link.c, with the real decoder, settle
// rule and ticket book (link_frame.c, link_cli.c), against stand-ins for the
// clock, the UART and the DMA ring (link_standin/). Image 1.15, review finding
// V114-F2.
//
// The 1.14 review compiled pi_link_service(), cli_request() and cancel_waiting()
// the same way and showed the board running a command whose own CLI_ABORT was
// already in RAM: the superloop's pass released only the snapshot taken one pass
// earlier, which ended at the CLI, and a USB command between the two passes left
// the abort above it. link_test.c's look-ahead case had given the scanner both
// frames at once, so it could not see that.
//
// The ring here is the real one in pi_link.c (s_rx). The test advances the DMA's
// write index as bytes "arrive", and each byte lands in the ring LAND_US after
// that -- the lag LINK_RX_SETTLE_US covers -- so a look-ahead that reads up to the
// index without waiting reads bytes that are not there yet. The clock moves on
// 1 us at every read of it.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "link_standin.h"
#if defined(_MSC_VER)
// s_rx's alignment: the board's DMA ring wrap needs it; ring_w() masks either way.
#define __attribute__(x)
#endif
static int test_usb_printf(const char *fmt, ...);
#define printf test_usb_printf
#include "pi_link.c"
#undef printf

static const char *test_name;
#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: %s failed: %s\n", __FILE__, __LINE__, test_name, #c); \
    return false; } } while (0)

// --- the clock, and the DMA's late landing --------------------------------------
#define LAND_US 10u
static uint64_t g_us = 1000u;
typedef struct { uint32_t idx; uint8_t b; uint64_t at; } pend_t;
static pend_t g_pend[4096];
static size_t g_npend;

static void land(void) {
    size_t k = 0u;
    for (size_t i = 0; i < g_npend; i++) {
        if (g_pend[i].at <= g_us) s_rx[g_pend[i].idx] = g_pend[i].b;
        else g_pend[k++] = g_pend[i];
    }
    g_npend = k;
}

uint64_t        time_us_64(void) { g_us += 1u; land(); return g_us; }
absolute_time_t get_absolute_time(void) { return time_us_64(); }
uint32_t        to_ms_since_boot(absolute_time_t t) { return (uint32_t)(t / 1000u); }
static void     pause_us(uint64_t us) { g_us += us; land(); }

// --- the DMA ring's write index -----------------------------------------------------
static dma_hw_t g_dma;
dma_hw_t *const dma_hw = &g_dma;
static uint32_t g_w;                          // the next ring slot the DMA writes

static void arrive(const uint8_t *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (g_npend < sizeof(g_pend) / sizeof(g_pend[0])) {
            g_pend[g_npend++] = (pend_t){ g_w, b[i], g_us + LAND_US };
        } else {
            s_rx[g_w] = b[i];
        }
        g_w = (g_w + 1u) & (RX_RING - 1u);
        if (g_dma.ch[0].transfer_count > 0u) g_dma.ch[0].transfer_count--;
    }
    g_dma.ch[0].write_addr = (uintptr_t)&s_rx[g_w];
}

int  dma_claim_unused_channel(bool required) { (void)required; return 0; }
dma_channel_config dma_channel_get_default_config(uint ch) { (void)ch; dma_channel_config c = { 0u }; return c; }
void channel_config_set_transfer_data_size(dma_channel_config *c, enum dma_channel_transfer_size s) { (void)c; (void)s; }
void channel_config_set_read_increment(dma_channel_config *c, bool incr) { (void)c; (void)incr; }
void channel_config_set_write_increment(dma_channel_config *c, bool incr) { (void)c; (void)incr; }
void channel_config_set_ring(dma_channel_config *c, bool write, uint bits) { (void)c; (void)write; (void)bits; }
void channel_config_set_dreq(dma_channel_config *c, uint dreq) { (void)c; (void)dreq; }
void dma_channel_set_config(uint ch, const dma_channel_config *c, bool trigger) { (void)ch; (void)c; (void)trigger; }
void dma_channel_set_read_addr(uint ch, const volatile void *a, bool trigger) { (void)ch; (void)a; (void)trigger; }
void dma_channel_set_write_addr(uint ch, volatile void *a, bool trigger) {
    (void)trigger;
    g_dma.ch[ch].write_addr = (uintptr_t)a;
    g_w = 0u;
}
void dma_channel_set_trans_count(uint ch, uint32_t n, bool trigger) {
    (void)trigger;
    g_dma.ch[ch].transfer_count = n;
}
uint32_t dma_encode_endless_transfer_count(void) { return 0xF0000000u; }

// --- the UART: what the board sends ---------------------------------------------------
struct uart_inst { int unused; };
static struct uart_inst g_uart1;
uart_inst_t *const standin_uart1 = &g_uart1;
static uart_hw_t g_uart_hw;
static uint8_t g_tx[65536];
static size_t  g_ntx;
uint uart_init(uart_inst_t *u, uint baud) { (void)u; return baud; }
void uart_set_format(uart_inst_t *u, uint d, uint s, int p) { (void)u; (void)d; (void)s; (void)p; }
void uart_set_hw_flow(uart_inst_t *u, bool cts, bool rts) { (void)u; (void)cts; (void)rts; }
void uart_set_fifo_enabled(uart_inst_t *u, bool on) { (void)u; (void)on; }
uint uart_get_dreq_num(uart_inst_t *u, bool tx) { (void)u; (void)tx; return 0u; }
uart_hw_t *uart_get_hw(uart_inst_t *u) { (void)u; return &g_uart_hw; }
bool uart_is_writable(uart_inst_t *u) { (void)u; return true; }
void uart_putc_raw(uart_inst_t *u, char c) { (void)u; if (g_ntx < sizeof g_tx) g_tx[g_ntx++] = (uint8_t)c; }

// --- the rest of the board ------------------------------------------------------------
stdio_driver_t stdio_usb;
static bool         g_stdio_usb_enabled = true;
static bool         g_stdio_usb_enabled_at_dispatch = true;
static shot_state_t g_shot_state = SHOT_IDLE;
static bool         g_shot_busy = false;
static bool         g_usb_backpressure = false;
static unsigned     g_usb_writes = 0u;
static unsigned     g_usb_flushes = 0u;
static unsigned     g_usb_writes_at_dispatch = 0u;
static uint64_t     g_dispatch_us = 0u;
static char         g_usb_last[256];
static uint32_t     g_cdc_room, g_cdc_queued;
static bool         g_arm_ack_route;
bool stdio_usb_connected(void) { return true; }
uint32_t save_and_disable_interrupts(void) { return 0u; }
void restore_interrupts(uint32_t state) { (void)state; }
uint32_t tud_cdc_write_available(void) { return g_cdc_room; }
uint32_t tud_cdc_write(const void *data, uint32_t len) {
    if (len >= sizeof g_usb_last || len > g_cdc_room) return 0u;
    memcpy(g_usb_last, data, len); g_usb_last[len] = '\0';
    g_cdc_queued += len; return len;
}
uint32_t tud_cdc_write_flush(void) { return g_cdc_queued; }


shot_state_t shot_state(void) { return g_shot_state; }
bool shot_busy(void) { return g_shot_busy; }

static void test_usb_stall_write(void) {
    if (g_stdio_usb_enabled) {
        g_usb_writes++;
        if (g_usb_backpressure) g_us += 35000u; // modeled 35 ms USB CDC stall!
    }
}

static int test_usb_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(g_usb_last, sizeof g_usb_last, fmt, ap);
    va_end(ap);
    test_usb_stall_write();
    return r;
}

void stdio_set_driver_enabled(stdio_driver_t *d, bool on) {
    if (d == &stdio_usb) g_stdio_usb_enabled = on;
}
void stdio_flush(void) {
    if (g_stdio_usb_enabled) {
        g_usb_flushes++;
        if (g_usb_backpressure) g_us += 35000u;
    }
}

static const uint32_t *g_rand;
static size_t g_nrand;
uint32_t get_rand_32(void) { return g_nrand ? (g_nrand--, *g_rand++) : 0x5EED0001u; }

static unsigned g_dispatched;
static char     g_ran[128];
static cli_remote_t g_remote_result = CLI_REMOTE_RAN;
cli_remote_t cli_run_remote(char *line) {
    g_dispatched++;
    g_usb_writes_at_dispatch = g_usb_writes;
    g_stdio_usb_enabled_at_dispatch = g_stdio_usb_enabled;
    g_dispatch_us = g_us;
    snprintf(g_ran, sizeof g_ran, "%s", line);
    if (g_arm_ack_route) {
        g_shot_state = SHOT_ARMED; // IDLE on entry, acquiring BEFORE the reply
        g_usb_backpressure = true;
        pi_link_arm_ack("shot ARMED (dry only, fixture).\n", false);
        return CLI_REMOTE_RAN;
    }
    if (g_remote_result == CLI_REMOTE_RAN) {
        // Model Pico SDK stdio fan-out: printf inside a handler writes to every
        // enabled driver (both s_link_stdio AND stdio_usb if still enabled!).
        test_usb_stall_write();
        link_out_chars("ran\n", 4);
    }
    return g_remote_result;
}
void cli_prompt_redraw(void) {
    // Mirror real cli_prompt_redraw(): deferred while acquiring/busy!
    if (shot_busy() || shot_state() != SHOT_IDLE) return;
    test_usb_stall_write();
}
static bool g_uart_connected = true;
static uint32_t g_boot_session_seen = 0u;
static unsigned g_sup_disconnects = 0u;
static uint32_t g_sup_active_id;
uint32_t shot_sup_active_id(void) { return g_sup_active_id; }
size_t link_sup_during_cli(uint8_t type, const uint8_t *p, size_t n, uint8_t *rsp) {
    if (type != LINK_SUP_CTL || n != LINK_SUP_SIMPLE_REQ_BYTES ||
        (p[0] != LINK_SUP_OP_CANCEL && p[0] != LINK_SUP_OP_HEARTBEAT)) return 0u;
    memset(rsp, 0, LINK_SUP_CTL_RSP_BYTES);
    if (p[0] == LINK_SUP_OP_CANCEL) g_sup_active_id = 0u;
    return LINK_SUP_CTL_RSP_BYTES;
}
void shot_set_boot_session(uint32_t id) { g_boot_session_seen = id; }
void shot_sup_on_transport_disconnect(void) { g_sup_disconnects++; }
bool safe_state_pi_uart_connected(void) { return g_uart_connected; }
size_t link_proto_handle(uint8_t type, const uint8_t *req, size_t req_len, uint8_t *rsp, size_t cap) {
    (void)type; (void)req; (void)req_len; (void)rsp; (void)cap;
    return 0u;
}

static bool g_pending, g_taken;
void pitrac_abort_clear(void) { g_pending = g_taken = false; }
void pitrac_abort_source(bool (*poll)(void)) { (void)poll; }
bool pitrac_abort_pending(void) { return g_pending; }
bool pitrac_abort_was_taken(void) { return g_taken; }

// --- the Pi's side ------------------------------------------------------------------
static uint8_t g_seq = 0x40u;

static uint8_t send(uint8_t type, const uint8_t *p, size_t n) {
    uint8_t f[LINK_MAX_FRAME];
    const uint8_t seq = g_seq++;
    arrive(f, link_frame_encode(f, sizeof f, type, seq, p, n));
    return seq;
}

static void put32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t get32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint8_t send_cli(uint32_t session, uint32_t ticket, const char *line) {
    uint8_t p[LINK_CLI_ID_BYTES + LINK_CLI_LINE_MAX];
    put32le(p, session);
    put32le(&p[4], ticket);
    const size_t n = strlen(line);
    memcpy(&p[LINK_CLI_ID_BYTES], line, n);
    return send(LINK_CLI, p, LINK_CLI_ID_BYTES + n);
}

static uint8_t send_abort(uint32_t session, uint32_t ticket) {
    uint8_t p[LINK_CLI_ID_BYTES];
    put32le(p, session);
    put32le(&p[4], ticket);
    return send(LINK_CLI_ABORT, p, sizeof p);
}

// The board's answers, decoded from what it sent.
typedef struct { uint8_t type, seq; size_t len; uint8_t p[LINK_MAX_PAYLOAD]; } frame_t;
static frame_t    g_ans[64];
static size_t     g_nans, g_tx_read;
static link_dec_t g_rxdec;

static const frame_t *answer(uint8_t type, uint8_t seq) {
    while (g_tx_read < g_ntx) {
        if (link_dec_push(&g_rxdec, g_tx[g_tx_read++], 0u) != LINK_DEC_FRAME || g_nans >= 64u) continue;
        frame_t *f = &g_ans[g_nans++];
        f->type = g_rxdec.type;
        f->seq  = g_rxdec.seq;
        f->len  = g_rxdec.len;
        memcpy(f->p, g_rxdec.payload, g_rxdec.len);
    }
    for (size_t i = g_nans; i-- > 0u; )
        if (g_ans[i].type == (uint8_t)(type | LINK_RESPONSE) && g_ans[i].seq == seq) return &g_ans[i];
    return NULL;
}

// One superloop pass, some time after the last.
static void pass(void) { pause_us(50u); pi_link_service(); }

static void boot(void) {
    link_dec_init(&g_rxdec);
    pi_link_init();
    pass();
    pass();
}

static uint32_t g_session;

// A ticket, as the Pi's tool gets one. 0 on failure.
static uint32_t begin(void) {
    const uint8_t seq = send(LINK_CLI_BEGIN, NULL, 0u);
    for (int i = 0; i < 4; i++) pass();
    const frame_t *a = answer(LINK_CLI_BEGIN, seq);
    if (!a || a->len != LINK_CLI_BEGIN_BYTES || a->p[0] != 0u) return 0u;
    g_session = get32le(&a->p[1]);
    return get32le(&a->p[5]);
}

// The result frame's fields: protocol 4 names the session as well as the ticket
// (image 1.16, review finding V115-F4).
static bool result_is(const frame_t *a, uint8_t status, uint8_t flags, uint32_t session,
                      uint32_t ticket) {
    return a && a->len == LINK_CLI_RESULT_BYTES && a->p[0] == status && a->p[1] == flags &&
           get32le(&a->p[2]) == session && get32le(&a->p[6]) == ticket;
}

// ---------------------------------------------------------------------------

// The review's case. The CLI arrives, and the superloop's next pass snapshots
// it (releasing only what came before). A USB command then holds the loop for
// about a second, and the CLI's own CLI_ABORT arrives and lands meanwhile. The
// pass after it releases the CLI. 1.14 dispatched it (count 1, cancelled 0), and
// answered the abort from the record of a command that had run.
static bool cancel_in_ram_before_dispatch(void) {
    boot();
    const uint32_t t = begin();
    CHECK(t == 1u);
    const uint8_t cseq = send_cli(g_session, t, "stat");
    pass();                                               // the snapshot now ends at the CLI
    CHECK(answer(LINK_CLI, cseq) == NULL && g_dispatched == 0u);
    const uint8_t aseq = send_abort(g_session, t);
    pause_us(999000u);                                    // the USB command
    pi_link_service();
    CHECK(g_dispatched == 0u);
    // Cancelled by the abort found behind it, then answered from that record:
    // CANCELLED, with REPEAT (as in 1.14 when its look-ahead did find the abort).
    CHECK(result_is(answer(LINK_CLI, cseq), 0u, LINK_CLI_F_CANCELLED | LINK_CLI_F_REPEAT, g_session, t));
    for (int i = 0; i < 4; i++) pass();
    CHECK(result_is(answer(LINK_CLI_ABORT, aseq), 0u, LINK_CLI_F_CANCELLED | LINK_CLI_F_REPEAT, g_session, t));
    CHECK(g_dispatched == 0u && s_cli_cancelled == 1u && s_cli_runs == 0u);
    return true;
}

// The settle rule is kept: the abort's bytes are counted by the DMA's index but
// land 10 us later, just as the pass that releases the CLI runs. A look-ahead
// that read up to the index at once would find zeros there and run the command.
static bool cancel_still_landing(void) {
    boot();
    const uint32_t t = begin();
    const uint8_t cseq = send_cli(g_session, t, "strobe pulse 20");
    pass();
    pause_us(50u);
    (void)send_abort(g_session, t);                       // index advanced; bytes not yet in RAM
    pi_link_service();
    CHECK(g_dispatched == 0u);
    CHECK(result_is(answer(LINK_CLI, cseq), 0u, LINK_CLI_F_CANCELLED | LINK_CLI_F_REPEAT, g_session, t));
    return true;
}

// The same with the abort split across the ring's end: the look-ahead reads it
// in two pieces through one decoder.
static bool cancel_across_the_wrap(void) {
    boot();
    const uint32_t t = begin();
    // Walk the ring on to 25 bytes short of its end with junk the decoder drops.
    static uint8_t junk[RX_RING];
    const uint32_t to_go = (RX_RING - 25u - g_w) & (RX_RING - 1u);
    arrive(junk, to_go);
    for (int i = 0; i < 4; i++) pass();
    CHECK(s_rd == RX_RING - 25u);
    const uint8_t cseq = send_cli(g_session, t, "stat");   // 18 bytes: ends 7 short of the end
    pass();
    (void)send_abort(g_session, t);                         // 14 bytes: 7 before the wrap, 7 after
    CHECK(g_w == 7u);
    pause_us(999000u);
    pi_link_service();
    CHECK(g_dispatched == 0u);
    CHECK(result_is(answer(LINK_CLI, cseq), 0u, LINK_CLI_F_CANCELLED | LINK_CLI_F_REPEAT, g_session, t));
    return true;
}

// Without an abort the command runs, once, and its answer says so.
static bool runs_without_abort(void) {
    boot();
    const uint32_t t = begin();
    const uint8_t cseq = send_cli(g_session, t, "stat");
    for (int i = 0; i < 4; i++) pass();
    CHECK(g_dispatched == 1u && !strcmp(g_ran, "stat"));
    CHECK(result_is(answer(LINK_CLI, cseq), 0u, 0u, g_session, t));
    // Its output frame names the session and the ticket, then the offset (V115-F4),
    // and the answer counts and checks the text.
    const frame_t *o = answer(LINK_CLI_OUT, cseq);
    CHECK(o && o->len == LINK_CLI_OUT_HDR + 4u && get32le(&o->p[0]) == g_session);
    CHECK(get32le(&o->p[4]) == t && get32le(&o->p[8]) == 0u && !memcmp(&o->p[12], "ran\n", 4));
    const frame_t *r = answer(LINK_CLI, cseq);
    CHECK(get32le(&r->p[10]) == 4u &&
          (uint16_t)(r->p[14] | (r->p[15] << 8)) == link_crc16((const uint8_t *)"ran\n", 4u, LINK_CRC_INIT));
    const uint8_t again = send_cli(g_session, t, "stat");   // the resend: from the record
    for (int i = 0; i < 4; i++) pass();
    CHECK(g_dispatched == 1u);
    CHECK(result_is(answer(LINK_CLI, again), 0u, LINK_CLI_F_REPEAT, g_session, t));
    return true;
}

// V114-N3: when a session's last number is issued, the next CLI_BEGIN starts a
// new session -- a new random id, never 0 and never the old one -- and the old
// session's tickets are refused rather than taken for the new ones.
static bool session_renewed_before_wrap(void) {
    static const uint32_t script[] = { 0x5EED0001u, 0u, 0x5EED0001u, 0x0BADCAFEu };
    g_rand = script;
    g_nrand = sizeof script / sizeof script[0];
    boot();
    CHECK(s_book.session == 0x5EED0001u);
    s_book.issued = UINT32_MAX - 1u;
    const uint32_t last = begin();
    CHECK(last == UINT32_MAX && g_session == 0x5EED0001u);
    const uint32_t next = begin();
    CHECK(g_session == 0x0BADCAFEu && next == 1u);
    uint8_t seq = send_cli(0x5EED0001u, last, "stat");     // the old session's last ticket
    for (int i = 0; i < 4; i++) pass();
    CHECK(g_dispatched == 0u && result_is(answer(LINK_CLI, seq), LINK_E_SESSION, 0u, 0x5EED0001u, last));
    seq = send_cli(0x0BADCAFEu, next, "id");
    for (int i = 0; i < 4; i++) pass();
    CHECK(g_dispatched == 1u && !strcmp(g_ran, "id"));
    CHECK(result_is(answer(LINK_CLI, seq), 0u, 0u, 0x0BADCAFEu, next));
    return true;
}

// V157-F1: With USB CDC back-pressure (35 ms stall per USB write/flush) during
// an active live shot (`shot_busy() == true`), a decoded ticketed Pi
// `strobe off` MUST dispatch `cli_run_remote("strobe off")` BEFORE any USB
// console echo or flush (0 prior USB writes, < 200 us latency, strictly before
// a scheduled +30,003 us tail edge -> 0 extra edges!). Deferred `[pi]` echo
// flushes once `shot_busy()` clears; ready-USB control echoes before dispatch
// and preserves ticket/replay semantics.
static bool v157_f1_busy_strobe_off_dispatches_before_usb_echo(void) {
    // (a) Active live shot + 35 ms USB CDC back-pressure -> zero USB delay before dispatch!
    g_shot_busy        = false;
    g_usb_backpressure = false;
    g_usb_writes       = 0u;
    g_usb_flushes      = 0u;
    g_usb_last[0]      = '\0';
    boot();
    const uint32_t t_stop = begin();

    g_shot_busy        = true;
    g_usb_backpressure = true;
    g_usb_writes       = 0u;
    g_usb_flushes      = 0u;
    g_dispatched       = 0u;

    const uint8_t cseq = send_cli(g_session, t_stop, "strobe off");
    pause_us(LAND_US + 2u);
    pass(); // settle snapshot
    const uint64_t t_req = g_us;
    pass(); // decodes & dispatches!

    CHECK(g_dispatched == 1u && !strcmp(g_ran, "strobe off"));
    CHECK(g_usb_writes_at_dispatch == 0u);          // ZERO USB writes before dispatch!
    CHECK(g_usb_writes == 0u && g_usb_flushes == 0u);
    CHECK((g_dispatch_us - t_req) < 200u);          // strictly before +30,003 us next tail edge!
    CHECK(result_is(answer(LINK_CLI, cseq), 0u, 0u, g_session, t_stop));

    // Once shot_busy() clears, next pi_link_service() flushes bounded ticket-tagged
    // echoes (`[pi #<ticket>] <cmd>`) in FIFO order without dropping 2 commands!
    const uint32_t t_stat0 = begin();
    g_shot_busy        = true;
    g_usb_backpressure = true;
    (void)send_cli(g_session, t_stat0, "stat");
    for (int i = 0; i < 4; i++) pass();
    CHECK(g_usb_writes == 0u && g_usb_flushes == 0u);
    g_shot_busy        = false;
    g_usb_backpressure = false;
    pi_link_service();
    CHECK(g_usb_writes == 2u && strstr(g_usb_last, "stat") != NULL);

    // Overflow (> DEFERRED_ECHO_SLOTS = 4) explicitly counts and reports drops:
    g_usb_writes = 0u;
    g_shot_busy = true;
    for (unsigned k = 0; k < DEFERRED_ECHO_SLOTS + 2u; k++) {
        const uint32_t tk = begin();
        (void)send_cli(g_session, tk, "stat");
        for (int i = 0; i < 4; i++) pass();
    }
    CHECK(g_usb_writes == 0u);
    pi_link_stat_t st_busy;
    pi_link_status(&st_busy);
    CHECK(st_busy.cli_echo_dropped == 2u);
    g_shot_busy = false;
    pi_link_service();
    CHECK(g_usb_writes == DEFERRED_ECHO_SLOTS + 1u); // drop notice + 4 queued echoes

    // (b) Ready-USB idle control: echoes `[pi] stat` BEFORE dispatch & preserves replay!
    const uint32_t t_stat = begin();
    g_usb_writes = 0u;
    g_dispatched = 0u;
    const uint8_t sseq = send_cli(g_session, t_stat, "stat");
    for (int i = 0; i < 4; i++) pass();
    CHECK(g_dispatched == 1u && !strcmp(g_ran, "stat"));
    CHECK(g_usb_writes_at_dispatch == 1u && strstr(g_usb_last, "[pi] stat") != NULL);
    CHECK(result_is(answer(LINK_CLI, sseq), 0u, 0u, g_session, t_stat));

    const uint8_t rseq = send_cli(g_session, t_stat, "stat");
    for (int i = 0; i < 4; i++) pass();
    CHECK(g_dispatched == 1u);
    CHECK(result_is(answer(LINK_CLI, rseq), 0u, LINK_CLI_F_REPEAT, g_session, t_stat));
    return true;
}

// W1-7: Non-emergency Pi command refused during shot_busy() returns distinct
// LINK_E_BUSY (0xF8) with zero USB writes, and preserves LINK_E_BUSY on retry
// and CLI_ABORT query.
static bool w1_7_busy_link_status_retry_and_abort(void) {
    g_shot_busy        = false;
    g_usb_backpressure = false;
    g_remote_result    = CLI_REMOTE_RAN;
    boot();
    const uint32_t tk = begin();

    g_shot_busy        = true;
    g_usb_backpressure = true;
    g_usb_writes       = 0u;
    g_usb_flushes      = 0u;
    g_remote_result    = CLI_REMOTE_BUSY;

    const uint8_t seq1 = send_cli(g_session, tk, "stat");
    for (int i = 0; i < 4; i++) pass();
    CHECK(g_usb_writes == 0u && g_usb_flushes == 0u);
    CHECK(result_is(answer(LINK_CLI, seq1), LINK_E_BUSY, 0u, g_session, tk));

    // Retry of the same ticket returns LINK_E_BUSY | F_REPEAT
    const uint8_t seq2 = send_cli(g_session, tk, "stat");
    for (int i = 0; i < 4; i++) pass();
    CHECK(result_is(answer(LINK_CLI, seq2), LINK_E_BUSY, LINK_CLI_F_REPEAT, g_session, tk));

    // CLI_ABORT query returns LINK_E_BUSY | F_REPEAT
    const uint8_t seq3 = send_abort(g_session, tk);
    for (int i = 0; i < 4; i++) pass();
    CHECK(result_is(answer(LINK_CLI_ABORT, seq3), LINK_E_BUSY, LINK_CLI_F_REPEAT, g_session, tk));

    pi_link_stat_t st;
    pi_link_status(&st);
    CHECK(st.cli_busy == 1u);
    g_remote_result = CLI_REMOTE_RAN;
    g_shot_busy = false;
    g_usb_backpressure = false;
    return true;
}

// W1-16: UART1 RX DMA ring overrun (> RX_RING bytes arriving before service)
// and PL011 OE flag are detected, counted in rx_overruns, and reset the decoder.
static bool w1_16_rx_dma_overrun_detection(void) {
    g_shot_busy = false;
    g_remote_result = CLI_REMOTE_RAN;
    boot();
    // Flood > RX_RING bytes without servicing
    static uint8_t flood[RX_RING + 64u];
    memset(flood, 0x55, sizeof(flood));
    arrive(flood, sizeof(flood));
    for (int i = 0; i < 4; i++) pass();
    pi_link_stat_t st;
    pi_link_status(&st);
    CHECK(st.rx_overruns >= 1u);

    // PL011 OE bit also detected and cleared
    const uint32_t ov0 = st.rx_overruns;
    g_uart_hw.rsr = UART_UARTRSR_OE_BITS;
    pi_link_service();
    pi_link_status(&st);
    CHECK(st.rx_overruns == ov0 + 1u && g_uart_hw.rsr == 0u);

    // Subsequent clean frame still decodes and executes cleanly!
    const uint32_t tk = begin();
    CHECK(tk == 1u);
    (void)send_cli(g_session, tk, "stat");
    g_uart_hw.rsr = UART_UARTRSR_OE_BITS; // unread request, continuity of its cancel unknown
    for (int i = 0; i < 4; i++) pass();
    CHECK(g_dispatched == 0u);
    const uint8_t fresh = send_cli(g_session, tk, "stat");
    for (int i = 0; i < 4; i++) pass();
    CHECK(result_is(answer(LINK_CLI, fresh), 0u, 0u, g_session, tk));
    CHECK(g_dispatched == 1u);
    return true;
}

// F3: In BOTH SHOT_ARMED and SHOT_SETTLING (where shot_busy() == false!),
// Pi link commands (including refused bulk commands like `help` and emergency
// `strobe live off`) under 35 ms USB CDC back-pressure MUST NOT echo, print,
// flush, or redraw prompt on USB CDC (0 USB writes, 0 USB flushes, stdio_usb
// disabled during cli_run_remote, total elapsed << 28,000 us ADC cadence guard),
// while still streaming their output cleanly over UART1 and flushing deferred
// ticketed echoes once SHOT_IDLE returns!
static bool f3_armed_and_settling_usb_backpressure_zero_stall(void) {
    const shot_state_t states[2] = { SHOT_ARMED, SHOT_SETTLING };
    const char *cmds[2] = { "help", "strobe live off" };
    for (int si = 0; si < 2; si++) {
        g_shot_state        = SHOT_IDLE;
        g_shot_busy         = false;
        g_usb_backpressure  = false;
        g_stdio_usb_enabled = true;
        g_remote_result     = CLI_REMOTE_RAN;
        boot();

        for (int ci = 0; ci < 2; ci++) {
            const uint32_t tk = begin();
            g_shot_state        = states[si];
            g_shot_busy         = false; // production armed/settling value!
            g_usb_backpressure  = true;
            g_usb_writes        = 0u;
            g_usb_flushes       = 0u;
            g_dispatched        = 0u;

            const uint64_t t_req = g_us;
            const uint8_t seq = send_cli(g_session, tk, cmds[ci]);
            for (int i = 0; i < 4; i++) pass();
            const uint64_t elapsed = g_us - t_req;

            CHECK(g_dispatched == 1u);
            CHECK(!g_stdio_usb_enabled_at_dispatch); // stdio_usb disabled during handler!
            CHECK(g_stdio_usb_enabled);              // symmetrically re-enabled after!
            CHECK(g_usb_writes == 0u && g_usb_flushes == 0u);
            CHECK(elapsed < 28000u);                 // strictly below 28 ms ARMED cadence limit!
            CHECK(result_is(answer(LINK_CLI, seq), 0u, 0u, g_session, tk));
            CHECK(strcmp(g_ran, cmds[ci]) == 0);
        }

        // Still acquiring -> deferred echoes stay queued (0 USB writes)
        pi_link_service();
        CHECK(g_usb_writes == 0u);

        // Once SHOT_IDLE returns -> deferred ticketed echoes flush cleanly!
        g_shot_state       = SHOT_IDLE;
        g_usb_backpressure = false;
        pi_link_service();
        CHECK(g_usb_writes == 2u && strstr(g_usb_last, "strobe live off") != NULL);
    }
    g_shot_state=SHOT_IDLE; g_shot_busy=false; g_usb_backpressure=false;
    boot();
    const uint32_t tk=begin();
    g_usb_writes=g_usb_flushes=g_cdc_queued=g_cdc_room=0u;
    g_arm_ack_route=true;
    const uint8_t seq=send_cli(g_session,tk,"shot arm");
    for (int i=0;i<4;i++) pass();
    g_arm_ack_route=false;
    CHECK(g_us - g_dispatch_us < 28000u && g_usb_writes == g_usb_writes_at_dispatch);
    CHECK(g_usb_flushes == 0u && g_cdc_queued == 0u);
    CHECK(result_is(answer(LINK_CLI,seq),0u,0u,g_session,tk));
    CHECK(s_cli_out.sent == strlen("shot ARMED (dry only, fixture).\n"));
    g_cdc_room=3u; // not enough for a whole line: no misleading prefix
    pi_link_arm_ack("unused", true);
    CHECK(g_cdc_queued == 0u);
    g_cdc_room=64u;
    pi_link_arm_ack("unused", true);
    CHECK(!strcmp(g_usb_last,"shot SETTLING (LIVE).\r\n") && g_cdc_queued==strlen(g_usb_last));
    g_shot_state = SHOT_SETTLING;
    pi_link_arm_ack("mic warmup", false);
    CHECK(!strcmp(g_usb_last,"shot SETTLING (dry only).\r\n"));
    g_cdc_room = g_cdc_queued = 0u;
    pi_link_probe_ack();
    CHECK(g_cdc_queued == 0u);
    g_cdc_room = 64u;
    pi_link_probe_ack();
    CHECK(!strcmp(g_usb_last,"shot probe accepted.\r\n") && g_cdc_queued == strlen(g_usb_last));
    g_shot_state=SHOT_IDLE; g_usb_backpressure=false;
    return true;
}

// 1.74 (Scope B): pi_link_init() synchronizes boot_session_id to shot.c and
// UART disconnect notifies shot_sup_on_transport_disconnect() immediately!
static bool v174_boot_session_and_disconnect_hook(void) {
    g_uart_connected = true;
    g_boot_session_seen = 0u;
    g_sup_disconnects = 0u;
    boot();
    CHECK(begin() != 0u);
    CHECK(g_boot_session_seen != 0u && g_boot_session_seen == g_session);
    pi_link_service(); // observes connected
    CHECK(g_sup_disconnects == 0u);
    g_uart_connected = false;
    pi_link_service(); // transition connected -> disconnected!
    CHECK(g_sup_disconnects == 1u);
    g_uart_connected = true;
    pi_link_service(); // reconnect does NOT fire extra disconnect
    CHECK(g_sup_disconnects == 1u);
    // The blocking calibration command drains this very UART ring in
    // cli_poll(), NOT pi_link_service(). Never drop an owner's stop there.
    g_sup_active_id = 17u;
    uint8_t ctl[LINK_SUP_SIMPLE_REQ_BYTES] = {LINK_SUP_OP_HEARTBEAT, 1u};
    put32le(&ctl[2], g_session); put32le(&ctl[6], 17u);
    const uint8_t hb = send(LINK_SUP_CTL, ctl, sizeof ctl);
    pause_us(50u); CHECK(!cli_poll()); pause_us(50u); CHECK(!cli_poll());
    CHECK(answer(LINK_SUP_CTL, hb) && answer(LINK_SUP_CTL, hb)->len == LINK_SUP_CTL_RSP_BYTES);
    ctl[0] = LINK_SUP_OP_CANCEL;
    const uint8_t cn = send(LINK_SUP_CTL, ctl, sizeof ctl);
    CHECK(cli_poll()); // DMA index has advanced; bytes are still landing
    CHECK(g_sup_active_id == 0u && answer(LINK_SUP_CTL, cn) && answer(LINK_SUP_CTL, cn)->p[0] == 0u);
    // An unused ticket issued to calibration must not outlive its owner.
    g_sup_active_id = 18u;
    const uint32_t old_ticket = begin();
    CHECK(old_ticket != 0u);
    g_sup_active_id = 0u;
    unsigned before = g_dispatched;
    const uint8_t late = send_cli(g_session, old_ticket, "strobe live on confirm");
    for (int i = 0; i < 4; ++i) pass();
    CHECK(g_dispatched == before && answer(LINK_CLI, late) &&
          (answer(LINK_CLI, late)->p[1] & LINK_CLI_F_CANCELLED));
    return true;
}

int main(int argc, char **argv) {
    static const struct { const char *name; bool (*run)(void); } cases[] = {
#define TEST(n) { #n, n }
        TEST(cancel_in_ram_before_dispatch), TEST(cancel_still_landing),
        TEST(cancel_across_the_wrap), TEST(runs_without_abort),
        TEST(session_renewed_before_wrap),
        TEST(v157_f1_busy_strobe_off_dispatches_before_usb_echo),
        TEST(w1_7_busy_link_status_retry_and_abort),
        TEST(w1_16_rx_dma_overrun_detection),
        TEST(f3_armed_and_settling_usb_backpressure_zero_stall),
        TEST(v174_boot_session_and_disconnect_hook),
#undef TEST
    };
    if (argc == 2) {
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            if (strcmp(argv[1], cases[i].name) != 0) continue;
            test_name = cases[i].name;
            if (!cases[i].run()) return 1;
            printf("PASS %s\n", test_name);
            return 0;
        }
    }
    fprintf(stderr, "Expected one registered test name\n");
    return 2;
}
