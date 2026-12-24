#include <stdint.h>
#include <stdbool.h>
#include "arch/cpu.h"
#include "drivers/pci.h"
#include "drivers/audio.h"
#include "drivers/timer.h"
#include "core/kprintf.h"
#include "core/spinlock.h"
#include "mm/pmm.h"

// Intel High Definition Audio (PCI class 04/03; QEMU: intel-hda with hda-output or hda-duplex).
// The probe resets the controller, talks to the codecs through the CORB/RIRB rings (polled), and
// in the first codec with an audio function group routes every output pin (line out, speaker,
// headphones) to a DAC, unmuted at 0 dB. Those DACs all listen to stream tag 1: the first
// output stream descriptor, whose buffer descriptor list is the audio ring, one entry per period,
// each interrupting when played. The stream runs while periods are queued and stops a period
// after the last is played; the next play resets it and starts it there, with the list rotated so
// that period is entry 0. (A period queued in that silent one is partly played: an underrun.)
// shortcut: no jack sensing, widget power states or Intel's TCSEL/snoop quirks; the M29 laptops

#define GCAP      0x00
#define GCTL      0x08
#define STATESTS  0x0E
#define INTCTL    0x20
#define CORBLBASE 0x40
#define CORBUBASE 0x44
#define CORBWP    0x48
#define CORBRP    0x4A
#define CORBCTL   0x4C
#define CORBSIZE  0x4E
#define RIRBLBASE 0x50
#define RIRBUBASE 0x54
#define RIRBWP    0x58
#define RINTCNT   0x5A
#define RIRBCTL   0x5C
#define RIRBSTS   0x5D
#define RIRBSIZE  0x5E
// in a stream descriptor
#define SD_CTL    0x00 // byte 0: SRST, RUN, IOCE; byte 2 bits 4-7: the stream tag
#define SD_STS    0x03
#define SD_LPIB   0x04
#define SD_CBL    0x08
#define SD_LVI    0x0C
#define SD_FMT    0x12
#define SD_BDPL   0x18
#define SD_BDPU   0x1C
#define CTL_SRST  1
#define CTL_RUN   2
#define CTL_IOCE  4
#define STS_BCIS  4
#define STREAM_TAG 1
#define FORMAT    0x0011 // 48 kHz, 16 bits, 2 channels (stream format and converter format alike)

// codec verbs: 12-bit verbs carry an 8-bit payload, 4-bit ones (format, amp) a 16-bit one
#define GET_PARAM      0xF0000
#define GET_CONN       0xF0200
#define GET_CONFIG     0xF1C00
#define SET_CONN       0x70100
#define SET_POWER      0x70500
#define SET_STREAM     0x70600
#define SET_PIN_CTL    0x70700
#define SET_EAPD       0x70C00
#define SET_FORMAT     0x20000
#define SET_AMP        0x30000
#define AMP_OUT        0xB000 // output amp, left and right; unmuted
#define AMP_IN         0x7000 // input amp (index in bits 8-11), left and right; unmuted
#define P_SUB_NODES    0x04
#define P_FG_TYPE      0x05
#define P_WIDGET_CAPS  0x09
#define P_PIN_CAPS     0x0C
#define P_IN_AMP       0x0D
#define P_CONN_LEN     0x0E
#define P_OUT_AMP      0x12
#define W_DAC          0
#define W_MIXER        2
#define W_PIN          4
#define CAP_IN_AMP     (1 << 1)
#define CAP_OUT_AMP    (1 << 2)
#define CAP_CONN_LIST  (1 << 8)
#define PIN_OUT        (1 << 4)
#define PIN_EAPD       (1 << 16)
#define PIN_CTL_OUT    0x40
#define PIN_CTL_HP     0x80

struct bdl_entry { uint64_t addr; uint32_t len, flags; };

static struct {
    volatile uint8_t *base, *sd;      // registers; the output stream descriptor's
    volatile uint32_t *corb, *rirb;
    unsigned corb_n, rirb_n, corb_wp, rirb_rp;
    unsigned cad, afg;                // the codec in use and its audio function group
    bool broken;                      // a codec command timed out
    struct bdl_entry *bdl;
    uint64_t bdl_phys;
    spinlock_t lock;                  // guards running, queued, last, silent
    bool running;
    unsigned queued;                  // periods queued and not yet played
    unsigned last;                    // the list entry being played at the last interrupt
    unsigned silent;                  // entries played since the last queued one
    struct audio_dev dev;
} hda = { .lock = SPINLOCK_INIT };

#define R8(o)  (*(volatile uint8_t *)(hda.base + (o)))
#define R16(o) (*(volatile uint16_t *)(hda.base + (o)))
#define R32(o) (*(volatile uint32_t *)(hda.base + (o)))
#define SD8(o)  (*(volatile uint8_t *)(hda.sd + (o)))
#define SD16(o) (*(volatile uint16_t *)(hda.sd + (o)))
#define SD32(o) (*(volatile uint32_t *)(hda.sd + (o)))
// true once cond holds, false if it doesn't within ms; interrupts on
#define WAIT(cond, ms) ({ uint64_t d_ = timer_ns() + (ms) * 1000000ull; bool ok_; \
    while (!(ok_ = (cond)) && timer_ns() < d_) cpu_relax(); ok_; })

// sends a verb to node nid of the codec in use and returns its response (0 after a timeout)
static uint32_t cmd(unsigned nid, uint32_t verb)
{
    if (hda.broken)
        return 0;
    hda.corb_wp = (hda.corb_wp + 1) % hda.corb_n;
    hda.corb[hda.corb_wp] = (uint32_t)hda.cad << 28 | nid << 20 | verb;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    R16(CORBWP) = hda.corb_wp;
    // RIRBWP is the last entry written; unsolicited responses are never enabled
    if (!WAIT((R16(RIRBWP) & 0xFF) != hda.rirb_rp, 10))
    {
        hda.broken = true;
        return 0;
    }
    hda.rirb_rp = (hda.rirb_rp + 1) % hda.rirb_n;
    R8(RIRBSTS) = 5; // clear the response and overrun flags (below)
    return hda.rirb[2 * hda.rirb_rp];
}

static uint32_t param(unsigned nid, unsigned p)
{
    return cmd(nid, GET_PARAM | p);
}

// the 0 dB step of a widget's amp (P_IN_AMP or P_OUT_AMP), which may be the function group's
static uint32_t gain(unsigned nid, unsigned p)
{
    uint32_t caps = param(nid, p);
    return (caps ? caps : param(hda.afg, p)) & 0x7F;
}

// Finds a path of at most depth hops from nid to a DAC through the connection lists, selects it
// and unmutes it; the DAC gets our stream. True if there is one.
static bool route(unsigned nid, int depth)
{
    uint32_t caps = param(nid, P_WIDGET_CAPS);
    unsigned type = caps >> 20 & 0xF;
    bool found = false;
    if (type == W_DAC)
    {
        cmd(nid, SET_STREAM | STREAM_TAG << 4);
        cmd(nid, SET_FORMAT | FORMAT);
        found = true;
    }
    else if (depth > 0 && (caps & CAP_CONN_LIST))
    {
        uint32_t info = param(nid, P_CONN_LEN);
        bool wide = info & 0x80; // 16-bit entries, two per response; else 8-bit, four
        unsigned len = info & 0x7F;
        for (unsigned j = 0; j < len && !found; j++)
        {
            uint32_t entries = cmd(nid, GET_CONN | (j & (wide ? ~1u : ~3u)));
            // shortcut: an entry marking a range of nodes is taken as the single node it names
            unsigned c = wide ? entries >> 16 * (j & 1) & 0x7FFF : entries >> 8 * (j & 3) & 0x7F;
            if (!route(c, depth - 1))
                continue;
            found = true;
            if (type == W_MIXER && (caps & CAP_IN_AMP))
                cmd(nid, SET_AMP | AMP_IN | j << 8 | gain(nid, P_IN_AMP));
            else if (type != W_MIXER && len > 1)
                cmd(nid, SET_CONN | j);
        }
    }
    if (found && (caps & CAP_OUT_AMP))
        cmd(nid, SET_AMP | AMP_OUT | gain(nid, P_OUT_AMP));
    return found;
}

// routes the output pins of the codec in use; how many it routed
static unsigned setup_codec(void)
{
    uint32_t groups = param(0, P_SUB_NODES);
    for (unsigned fg = groups >> 16 & 0xFF, fg_end = fg + (groups & 0xFF); fg < fg_end; fg++)
    {
        if ((param(fg, P_FG_TYPE) & 0xFF) != 1) // not audio (a modem)
            continue;
        hda.afg = fg;
        cmd(fg, SET_POWER | 0); // D0
        unsigned routed = 0;
        uint32_t nodes = param(fg, P_SUB_NODES);
        for (unsigned nid = nodes >> 16 & 0xFF, end = nid + (nodes & 0xFF); nid < end; nid++)
        {
            if ((param(nid, P_WIDGET_CAPS) >> 20 & 0xF) != W_PIN)
                continue;
            uint32_t pin = param(nid, P_PIN_CAPS), config = cmd(nid, GET_CONFIG);
            unsigned device = config >> 20 & 0xF; // 0 line out, 1 speaker, 2 headphones
            if (!(pin & PIN_OUT) || config >> 30 == 1 || device > 2 || !route(nid, 4)) // 1: not connected
                continue;
            cmd(nid, SET_PIN_CTL | PIN_CTL_OUT | (device == 2 ? PIN_CTL_HP : 0));
            if (pin & PIN_EAPD)
                cmd(nid, SET_EAPD | 2); // external amplifier on
            routed++;
        }
        return routed;
    }
    return 0;
}

// resets the stopped stream and starts it at period first. From play: the stream is stopped,
// so no interrupt comes, and plays don't overlap (the audio layer's writer lock)
static void start_stream(unsigned first)
{
    WAIT(!(SD8(SD_CTL) & CTL_RUN), 10);
    SD8(SD_CTL) = CTL_SRST;
    WAIT(SD8(SD_CTL) & CTL_SRST, 10);
    SD8(SD_CTL) = 0;
    WAIT(!(SD8(SD_CTL) & CTL_SRST), 10);

    for (unsigned k = 0; k < AUDIO_PERIODS; k++)
        hda.bdl[k] = (struct bdl_entry){ hda.dev.ring[(first + k) % AUDIO_PERIODS], AUDIO_PERIOD, 1 }; // 1: interrupt
    SD32(SD_BDPL) = (uint32_t)hda.bdl_phys;
    SD32(SD_BDPU) = (uint32_t)(hda.bdl_phys >> 32);
    SD32(SD_CBL) = AUDIO_PERIOD * AUDIO_PERIODS;
    SD16(SD_LVI) = AUDIO_PERIODS - 1;
    SD16(SD_FMT) = FORMAT;
    SD8(SD_CTL + 2) = STREAM_TAG << 4;
    SD8(SD_STS) = 0x1C; // clear old status

    uint64_t flags = spin_lock_irqsave(&hda.lock);
    hda.last = hda.silent = 0;
    hda.running = true;
    SD8(SD_CTL) = CTL_RUN | CTL_IOCE;
    spin_unlock_irqrestore(&hda.lock, flags);
}

static void hda_play(struct audio_dev *d, unsigned i)
{
    (void)d;
    uint64_t flags = spin_lock_irqsave(&hda.lock);
    hda.queued++;
    bool start = !hda.running;
    spin_unlock_irqrestore(&hda.lock, flags);
    if (start)
        start_stream(i);
}

static void hda_irq(void)
{
    spin_lock(&hda.lock);
    uint8_t sts = SD8(SD_STS);
    SD8(SD_STS) = sts; // writing the bits clears them
    if (hda.running)
    {
        // entries played since last time: by the position, and at least one per interrupt
        // (on some chips the position lags the interrupt)
        unsigned now = SD32(SD_LPIB) / AUDIO_PERIOD % AUDIO_PERIODS;
        if ((sts & STS_BCIS) && now == hda.last)
            now = (now + 1) % AUDIO_PERIODS;
        for (; hda.last != now; hda.last = (hda.last + 1) % AUDIO_PERIODS)
        {
            if (hda.queued == 0)
            {
                hda.silent++;
                continue;
            }
            hda.queued--;
            audio_done(&hda.dev);
            hda.silent = 0;
        }
        // An entry is done when it has been read, which can be before the codec has played it
        // (QEMU's holds tens of ms), so one silent entry plays out before the stream stops.
        if (hda.queued == 0 && hda.silent > 0)
        {
            SD8(SD_CTL) = CTL_IOCE;
            hda.running = false;
        }
    }
    spin_unlock(&hda.lock);
}

// the CORB or RIRB size register: the largest size it offers; returns the number of entries
static unsigned ring_size(uint32_t reg)
{
    uint8_t caps = R8(reg) >> 4;
    unsigned code = caps & 4 ? 2 : caps & 2 ? 1 : 0;
    R8(reg) = code;
    return code == 2 ? 256 : code == 1 ? 16 : 2;
}

static int hda_probe(struct pci_device *pd)
{
    volatile uint8_t *base = pci_map_bar(pd, 0, NULL);
    if (hda.base != NULL || base == NULL || pci_enable_irq(pd, hda_irq) < 0)
        return -1; // the irq handler serves one controller only
    hda.base = base; // shortcut: stays claimed if the probe fails

    unsigned iss = R16(GCAP) >> 8 & 0xF, oss = R16(GCAP) >> 12 & 0xF;
    // reset (the rings stopped first, the firmware may have used them), then give the codecs
    // time to announce themselves (521 us, spec 4.3)
    R8(CORBCTL) = 0;
    R8(RIRBCTL) = 0;
    R32(GCTL) &= ~1u;
    bool ok = oss > 0 && WAIT(!(R32(GCTL) & 1), 100);
    R32(GCTL) |= 1;
    ok = ok && WAIT(R32(GCTL) & 1, 100);
    timer_sleep_ms(1);
    uint16_t codecs = R16(STATESTS);
    if (!ok || codecs == 0)
    {
        kprintf("hda: the controller did not come out of reset, or has no codec\n");
        return -1;
    }

    // CORB (commands) at the start of a page, RIRB (responses) halfway
    uint64_t rings = pmm_alloc();
    hda.corb = PHYS_TO_VIRT(rings);
    hda.rirb = PHYS_TO_VIRT(rings + 2048);
    hda.corb_n = ring_size(CORBSIZE);
    hda.rirb_n = ring_size(RIRBSIZE);
    R32(CORBLBASE) = (uint32_t)rings;
    R32(CORBUBASE) = (uint32_t)(rings >> 32);
    R16(CORBRP) = 0x8000; // reset the read pointer; some chips never show the bit, so no check
    WAIT(R16(CORBRP) & 0x8000, 1);
    R16(CORBRP) = 0;
    WAIT(!(R16(CORBRP) & 0x8000), 1);
    R16(CORBWP) = 0;
    R32(RIRBLBASE) = (uint32_t)(rings + 2048);
    R32(RIRBUBASE) = (uint32_t)((rings + 2048) >> 32);
    R16(RIRBWP) = 0x8000; // reset the write pointer
    R16(RINTCNT) = 1;
    hda.corb_wp = hda.rirb_rp = 0;
    R8(CORBCTL) = 2; // DMA on
    // DMA on, and the response flag in RIRBSTS: some controllers (QEMU) take no more commands after
    // RINTCNT responses until it is set and cleared. It interrupts nothing: INTCTL's CIE stays off
    R8(RIRBCTL) = 3;

    unsigned routed = 0;
    for (hda.cad = 0; hda.cad < 15; hda.cad++)
        if ((codecs >> hda.cad & 1) && (routed = setup_codec()) > 0)
            break;
    if (routed == 0 || hda.broken)
    {
        kprintf("hda: no codec with an output pin that reaches a DAC%s\n", hda.broken ? " (a command timed out)" : "");
        return -1;
    }

    hda.sd = hda.base + 0x80 + 0x20 * iss; // output streams come after the input ones
    hda.bdl_phys = pmm_alloc();
    hda.bdl = PHYS_TO_VIRT(hda.bdl_phys);
    for (int i = 0; i < AUDIO_PERIODS; i++)
        hda.dev.ring[i] = pmm_alloc();
    R32(INTCTL) = 1u << 31 | 1u << iss; // global, and this stream's
    kprintf("hda: codec %u, %u output pin%s routed\n", hda.cad, routed, routed == 1 ? "" : "s");
    hda.dev.name = "hda";
    hda.dev.play = hda_play;
    audio_register(&hda.dev);
    return 0;
}

static const struct pci_id hda_ids[] = { { PCI_ANY, PCI_ANY, 0x04, 0x03 }, { 0 } };
const struct pci_driver hda_driver = { "hda", hda_ids, hda_probe };
