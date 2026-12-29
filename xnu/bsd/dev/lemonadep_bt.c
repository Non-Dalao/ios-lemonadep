/*
 * OnePlus 9 Pro (lemonadep / SM8350) QCA6490 Bluetooth UART + Firmware Loader + Live BLE Scan
 * + SM8350 ADSP SMEM/IPCC readiness probe.
 */
#include <pexpert/arm64/board_config.h>
#if defined(ARM64_BOARD_CONFIG_LEMONADEP)

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>
#include "lemonadep_bt_fw.h"

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern int sweet_rpmh_vreg_enable(const char *res, unsigned mv);
int lemonadep_bt_probe(char *out, size_t outsz);
int lemonadep_adsp_probe(char *out, size_t outsz);

#define GCC_PA   0x00100000ull
#define TLMM_PA  0x0f100000ull
#define UART_PA  0x00890000ull
#define BIT(n)   (1u << (n))

static inline uint32_t b_rd(vm_offset_t base, uint32_t off) {
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}
static inline void b_wr(vm_offset_t base, uint32_t off, uint32_t v) {
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = v;
	__asm__ volatile("dsb osh" ::: "memory");
}
static void b_gpio(vm_offset_t tlmm, uint32_t pin, uint32_t cfg, bool high) {
	b_wr(tlmm, pin * 0x1000u + 4u, high ? 2u : 0u);
	b_wr(tlmm, pin * 0x1000u, cfg);
}
static inline uint16_t b_le16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static inline uint32_t b_le32(const uint8_t *p) { return (uint32_t)b_le16(p) | ((uint32_t)b_le16(p + 2) << 16); }

static bool bt_uart_clock_7372800(vm_offset_t gcc) {
	b_wr(gcc, 0x1e4d8u, 384u);
	b_wr(gcc, 0x1e4dcu, ~(15625u - 384u) & 0xffffu);
	b_wr(gcc, 0x1e4e0u, ~15625u & 0xffffu);
	b_wr(gcc, 0x1e4d4u, 0x2601u);
	b_wr(gcc, 0x1e4d0u, 1u);
	for (unsigned i = 0; i < 10000u; i++) {
		if (!(b_rd(gcc, 0x1e4d0u) & 1u)) return true;
		delay(1);
	}
	return false;
}

static int bt_uart_quiesce(vm_offset_t uart) {
	for (unsigned attempt = 0; attempt < 2u; attempt++) {
		uint32_t active = b_rd(uart, 0x40u);
		if (!(active & 0x1001u)) break;
		if (active & 1u) b_wr(uart, 0x604u, attempt ? 2u : 4u);
		if (active & 0x1000u) b_wr(uart, 0x634u, attempt ? 2u : 4u);
		for (unsigned t = 0; t < 10000u && (b_rd(uart, 0x40u) & 0x1001u); t++) delay(1);
	}
	if (b_rd(uart, 0x40u) & 0x1001u) return ETIMEDOUT;
	unsigned words = b_rd(uart, 0x804u) & 0x1ffffffu;
	if (words > 64u) words = 64u;
	while (words--) (void)b_rd(uart, 0x780u);
	b_wr(uart, 0x618u, 0xffffffffu);
	b_wr(uart, 0x648u, 0xffffffffu);
	return 0;
}

static int bt_uart_tx(vm_offset_t uart, const uint8_t *buf, unsigned len) {
	for (unsigned t = 0; t < 50000u && (b_rd(uart, 0x40u) & 1u); t++) delay(1);
	if (b_rd(uart, 0x40u) & 1u) return EBUSY;
	b_wr(uart, 0x618u, 0xffffffffu);
	b_wr(uart, 0x270u, len);
	b_wr(uart, 0x600u, 1u << 27);
	for (unsigned i = 0; i < len; i++) {
		unsigned t;
		for (t = 0; t < 50000u; t++) {
			if ((b_rd(uart, 0x800u) & 0x0fffffffu) < 12u) break;
			delay(1);
		}
		if (t == 50000u) return ETIMEDOUT;
		b_wr(uart, 0x700u, buf[i]);
	}
	for (unsigned t = 0; t < 100000u; t++) {
		if (b_rd(uart, 0x610u) & 1u) {
			b_wr(uart, 0x618u, 1u);
			return 0;
		}
		delay(1);
	}
	return ETIMEDOUT;
}

/* Simple H4 byte ring so consecutive events / IBS bytes never get lost */
static uint8_t bt_ring[2048];
static unsigned bt_rhead, bt_rtail;

static void bt_rx_poll(vm_offset_t uart) {
	uint32_t st = b_rd(uart, 0x804u);
	unsigned words = st & 0x1ffffffu;
	while (words--) {
		unsigned nb = 4u;
		if (!words && (st & (1u << 31))) {
			nb = (st >> 28) & 7u;
			if (nb == 0u || nb > 4u) nb = 4u;
		}
		uint32_t w = b_rd(uart, 0x780u);
		for (unsigned b = 0; b < nb; b++) {
			uint8_t byte = (uint8_t)((w >> (8u * b)) & 0xffu);
			unsigned next = (bt_rhead + 1u) & (sizeof(bt_ring) - 1u);
			if (next != bt_rtail) {
				bt_ring[bt_rhead] = byte;
				bt_rhead = next;
			}
		}
	}
}

static bool bt_ring_pop(uint8_t *out) {
	if (bt_rtail == bt_rhead) return false;
	*out = bt_ring[bt_rtail];
	bt_rtail = (bt_rtail + 1u) & (sizeof(bt_ring) - 1u);
	return true;
}

/* Read one complete H4 event (skipping QCA IBS 0xfc..0xfe control bytes) */
static unsigned bt_rx_event(vm_offset_t uart, uint8_t *ev, unsigned max, unsigned timeout_ms) {
	unsigned got = 0, need = 3u;
	for (unsigned us = 0; us < timeout_ms * 10u; us++) {
		bt_rx_poll(uart);
		uint8_t b;
		while (bt_ring_pop(&b)) {
			if (got == 0) {
				if (b == 0xfdu) {
					/* QCA IBS_WAKE_IND -> reply IBS_WAKE_ACK (0xfc) */
					uint8_t ack = 0xfcu;
					(void)bt_uart_tx(uart, &ack, 1);
					continue;
				}
				if (b >= 0xfcu) continue;
				if (b != 0x04u) continue;
			}
			if (got < max) ev[got] = b;
			got++;
			if (got == 3u) need = 3u + ev[2];
			if (got >= need) return got;
		}
		delay(100);
	}
	return got;
}

static int bt_hci_cmd(vm_offset_t uart, uint16_t op, const uint8_t *p, uint8_t plen,
    bool wait, uint8_t *ev, unsigned *evlen, unsigned timeout_ms) {
	uint8_t pkt[260];
	pkt[0] = 0x01u;
	pkt[1] = (uint8_t)(op & 0xffu);
	pkt[2] = (uint8_t)(op >> 8);
	pkt[3] = plen;
	if (plen && p) memcpy(pkt + 4, p, plen);
	*evlen = 0;
	int err = bt_uart_tx(uart, pkt, 4u + plen);
	if (err || !wait) return err;
	for (int tries = 0; tries < 8; tries++) {
		unsigned n = bt_rx_event(uart, ev, 260u, timeout_ms);
		if (n < 4u) return ETIMEDOUT;
		if (ev[1] == 0x0eu && n >= 7u && b_le16(ev + 4) == op) {
			*evlen = n;
			return ev[6] ? EIO : 0;
		}
		if (ev[1] == 0x0fu && n >= 7u && b_le16(ev + 5) == op) {
			*evlen = n;
			return ev[3] ? EIO : 0;
		}
		if (op == 0xfc00u && ev[1] == 0xffu && n >= 6u && ev[3] == 0 && ev[4] == 4 && ev[5] == 0) {
			*evlen = n;
			return 0;
		}
	}
	return ETIMEDOUT;
}

static int bt_qca_download(vm_offset_t uart, const uint8_t *tlv, size_t size, bool skip_events) {
	size_t off = 0;
	unsigned seg = 0;
	while (off < size) {
		unsigned part = (unsigned)(size - off);
		if (part > 243u) part = 243u;
		uint8_t params[245], ev[260];
		unsigned evlen = 0;
		params[0] = 0x1eu;
		params[1] = (uint8_t)part;
		memcpy(params + 2, tlv + off, part);
		off += part;
		seg++;
		bool ack = !skip_events || (off == size);
		int err = bt_hci_cmd(uart, 0xfc00u, params, (uint8_t)(part + 2u), ack, ev, &evlen, 1500);
		if (err) {
			printf("LEM BT: TLV type=%u seg=%u failed err=%d\n", tlv[0], seg, err);
			return err;
		}
		if (skip_events && !ack) delay(500); /* pace 115200 baud slightly */
	}
	printf("LEM BT: TLV type=%u downloaded OK (%u bytes, %u segs)\n", tlv[0], (unsigned)size, seg);
	return 0;
}

static int bt_prepare_nvm(uint8_t *data, size_t n) {
	if (n < 4 || data[0] != 2) return EINVAL;
	for (size_t off = 4; off + 12 <= n;) {
		unsigned id = data[off] | ((unsigned)data[off + 1] << 8);
		unsigned len = data[off + 2] | ((unsigned)data[off + 3] << 8);
		if (off + 12 + len > n) return EINVAL;
		if (id == 17 && len >= 3) {
			data[off + 12 + 1] = 0; /* QCA_BAUDRATE_115200 */
			return 0;
		}
		off += 12 + len;
	}
	return ENOENT;
}

int
lemonadep_bt_probe(char *out, size_t outsz)
{
	static vm_offset_t gcc, tlmm, uart;
	static uint8_t nvm_buf[8192];
	if (!gcc)  gcc  = ml_io_map(GCC_PA,  0xa0000);
	if (!tlmm) tlmm = ml_io_map(TLMM_PA, 0x200000);
	if (!uart) uart = ml_io_map(UART_PA, 0x4000);
	if (!gcc || !tlmm || !uart) {
		if (out) snprintf(out, outsz, "BT ERR: io_map failed\n");
		return ENOMEM;
	}

	static const struct { const char *name; unsigned mv; } rails[] = {
		{ "smpb11", 950 }, { "smpc1", 1880 }, { "smpb12", 1350 }, { "ldoe7", 2800 },
	};
	for (unsigned i = 0; i < 4u; i++) {
		int err = sweet_rpmh_vreg_enable(rails[i].name, rails[i].mv);
		if (err) { if (out) snprintf(out, outsz, "BT ERR: rail %s (%d)\n", rails[i].name, err); return err; }
	}

	b_wr(gcc, 0x1e004u, b_rd(gcc, 0x1e004u) & ~BIT(1));
	b_wr(gcc, 0x1e008u, b_rd(gcc, 0x1e008u) & ~BIT(1));
	b_wr(gcc, 0x52010u, b_rd(gcc, 0x52010u) | BIT(0) | BIT(1) | BIT(2) | BIT(3) | BIT(8));
	unsigned t;
	for (t = 0; t < 10000u; t++) {
		if (!((b_rd(gcc, 0x1e004u) | b_rd(gcc, 0x1e008u) | b_rd(gcc, 0x1e4ccu)) & BIT(31))) break;
		delay(1);
	}
	if (t == 10000u || !bt_uart_clock_7372800(gcc)) {
		if (out) snprintf(out, outsz, "BT ERR: clock timeout\n");
		return ETIMEDOUT;
	}
	int err = bt_uart_quiesce(uart);
	if (err) { if (out) snprintf(out, outsz, "BT ERR: quiesce %d\n", err); return err; }

	/* Cold reset QCA6490 BT core */
	b_gpio(tlmm, 65u, 0x241u, false);
	delay(60000);
	b_gpio(tlmm, 65u, 0x241u, true);
	delay(60000);

	b_wr(tlmm, 68u * 0x1000u, (1u << 2) | 0u);
	b_wr(tlmm, 69u * 0x1000u, (1u << 2) | 1u);
	b_wr(tlmm, 70u * 0x1000u, (1u << 2) | 3u);
	b_wr(tlmm, 71u * 0x1000u, (1u << 2) | 0u);

	b_wr(uart, 0x48u, 0x41u); b_wr(uart, 0x4cu, 0x41u);
	b_wr(uart, 0x258u, 0u);   b_wr(uart, 0x22cu, 0u);
	b_wr(uart, 0x25cu, 2u);   b_wr(uart, 0x280u, 0u);
	b_wr(uart, 0x260u, 0xfu); b_wr(uart, 0x264u, 0u);
	b_wr(uart, 0x284u, 0x4380eu); b_wr(uart, 0x288u, 0xc3e0eu);
	b_wr(uart, 0x268u, 8u);   b_wr(uart, 0x28cu, 8u); b_wr(uart, 0x26cu, 0u);
	b_wr(uart, 0x294u, 160u); b_wr(uart, 0x2a4u, 0u); b_wr(uart, 0x2a8u, 0u);
	b_wr(uart, 0x80cu, 1u);   b_wr(uart, 0x810u, 0u); b_wr(uart, 0x814u, 6u);
	b_wr(uart, 0x618u, 0xffffffffu); b_wr(uart, 0x648u, 0xffffffffu);
	b_wr(uart, 0x630u, (1u << 27) | 0x80u);
	bt_rhead = bt_rtail = 0;

	uint8_t ev[260]; unsigned evlen = 0;
	err = bt_hci_cmd(uart, 0x0c03u, NULL, 0, true, ev, &evlen, 800);
	if (err) { if (out) snprintf(out, outsz, "BT ERR: ROM HCI_RESET (%d)\n", err); return err; }

	/* Read exact QCA6490 product / rom / soc version */
	uint8_t vreq = 0x19u;
	err = bt_hci_cmd(uart, 0xfc00u, &vreq, 1, true, ev, &evlen, 800);
	if (err || evlen < 21u) {
		if (out) snprintf(out, outsz, "BT ERR: QCA ver failed (err=%d len=%u)\n", err, evlen);
		return err ? err : EIO;
	}
	uint32_t prod = b_le32(ev + 9), soc = b_le32(ev + 17);
	uint16_t rom = b_le16(ev + 15), patch = b_le16(ev + 13);
	printf("LEM BT: QCA6490 ROM prod=%#x rom=%#x patch=%#x soc=%#x\n", prod, rom, patch, soc);

	const uint8_t *fw = NULL, *nvm = NULL;
	size_t fw_sz = 0, nvm_sz = 0;
	if (rom == 0x100u) {
		fw = lem_bt_patch_10; fw_sz = sizeof(lem_bt_patch_10);
		nvm = lem_bt_nvm_10;  nvm_sz = sizeof(lem_bt_nvm_10);
	} else if (rom == 0x201u) {
		fw = lem_bt_patch_21; fw_sz = sizeof(lem_bt_patch_21);
		nvm = lem_bt_nvm_21;  nvm_sz = sizeof(lem_bt_nvm_21);
	} else {
		if (out) snprintf(out, outsz, "BT ERR: unmatched prod=%#x rom=%#x soc=%#x\n", prod, rom, soc);
		return ENODEV;
	}

	if (nvm_sz > sizeof(nvm_buf)) return E2BIG;
	memcpy(nvm_buf, nvm, nvm_sz);
	if (bt_prepare_nvm(nvm_buf, nvm_sz)) {
		if (out) snprintf(out, outsz, "BT ERR: NVM prepare failed\n");
		return EINVAL;
	}

	printf("LEM BT: Downloading hpbtfw (%u B) + hpnv (%u B) at 115200 baud...\n",
	    (unsigned)fw_sz, (unsigned)nvm_sz);
	bool skip_ev = (fw[14] == 3u);
	err = bt_qca_download(uart, fw, fw_sz, skip_ev);
	if (err) { if (out) snprintf(out, outsz, "BT ERR: patch dl failed (%d)\n", err); return err; }
	delay(20000);
	err = bt_qca_download(uart, nvm_buf, nvm_sz, false);
	if (err) { if (out) snprintf(out, outsz, "BT ERR: nvm dl failed (%d)\n", err); return err; }

	/* Disable diag logging & reset into full Bluetooth 5.2 firmware */
	const uint8_t nolog[] = { 0x14u, 0x00u };
	(void)bt_hci_cmd(uart, 0xfc17u, nolog, sizeof(nolog), true, ev, &evlen, 800);
	err = bt_hci_cmd(uart, 0x0c03u, NULL, 0, true, ev, &evlen, 1500);
	if (err) { if (out) snprintf(out, outsz, "BT ERR: post-FW HCI_RESET (%d)\n", err); return err; }

	err = bt_hci_cmd(uart, 0x1001u, NULL, 0, true, ev, &evlen, 800);
	uint8_t hci_ver = (evlen >= 8) ? ev[7] : 0;
	uint16_t lmp_sub = (evlen >= 15) ? b_le16(ev + 13) : 0;

	/* Read factory Bluetooth MAC address (HCI_READ_BD_ADDR = 0x1009) */
	uint8_t mac[6] = { 0 };
	if (bt_hci_cmd(uart, 0x1009u, NULL, 0, true, ev, &evlen, 800) == 0 && evlen >= 13) {
		for (int i = 0; i < 6; i++) mac[i] = ev[12 - i];
	}

	/* Run 2.5-second LIVE over-the-air BLE passive scan! */
	const uint8_t mask[] = { 0xff, 0xff, 0xfb, 0xff, 0x07, 0xf8, 0xbf, 0x3d };
	const uint8_t le_mask[] = { 0x02, 0, 0, 0, 0, 0, 0, 0 };
	const uint8_t scan_p[] = { 0, 0x60, 0, 0x30, 0, 0, 0 };
	const uint8_t scan_on[] = { 1, 0 }, scan_off[] = { 0, 0 };
	unsigned ble_reports = 0;
	if (bt_hci_cmd(uart, 0x0c01u, mask, 8, true, ev, &evlen, 800) == 0 &&
	    bt_hci_cmd(uart, 0x2001u, le_mask, 8, true, ev, &evlen, 800) == 0 &&
	    bt_hci_cmd(uart, 0x200bu, scan_p, 7, true, ev, &evlen, 800) == 0 &&
	    bt_hci_cmd(uart, 0x200cu, scan_on, 2, true, ev, &evlen, 800) == 0) {
		uint64_t dl;
		clock_interval_to_deadline(2500, NSEC_PER_MSEC, &dl);
		while (mach_absolute_time() < dl) {
			unsigned n = bt_rx_event(uart, ev, 260u, 50);
			if (n >= 12u && ev[1] == 0x3eu && ev[3] == 0x02u) {
				ble_reports += ev[4];
				if (ble_reports <= 5u) {
					printf("LEM BT: BLE ADV #%u addr=%02x:%02x:%02x:%02x:%02x:%02x\n",
					    ble_reports, ev[12], ev[11], ev[10], ev[9], ev[8], ev[7]);
				}
			}
		}
		(void)bt_hci_cmd(uart, 0x200cu, scan_off, 2, true, ev, &evlen, 800);
	}

	printf("LEM BT: FULL FW LIVE! prod=%#x rom=%#x hci=%#x lmp=%#x mac=%02x:%02x:%02x:%02x:%02x:%02x ble_adv=%u\n",
	    prod, rom, hci_ver, lmp_sub, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], ble_reports);
	if (out) {
		snprintf(out, outsz, "BT_FW_OK prod=%#x rom=%#x hci=%#x lmp=%#x mac=%02x:%02x:%02x:%02x:%02x:%02x ble_adv=%u\n",
		    prod, rom, hci_ver, lmp_sub, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], ble_reports);
	}
	return 0;
}

int
lemonadep_adsp_probe(char *out, size_t outsz)
{
	static vm_offset_t smem, ipcc;
	if (!smem) smem = ml_io_map(0x80900000ull, 0x200000);
	if (!ipcc) ipcc = ml_io_map(0x00408000ull, 0x1000);
	if (!smem || !ipcc) {
		if (out) snprintf(out, outsz, "ADSP ERR: io_map failed\n");
		return ENOMEM;
	}
	/* SMEM $TOC sits at end - 0x1000 */
	const volatile uint8_t *toc = (const volatile uint8_t *)(smem + 0x200000 - 0x1000);
	uint32_t magic = *(const volatile uint32_t *)toc;
	uint32_t ver   = *(const volatile uint32_t *)(toc + 4);
	uint32_t nent  = *(const volatile uint32_t *)(toc + 8);
	uint32_t adsp_off = 0, adsp_sz = 0;
	for (uint32_t i = 0; i < nent && i < 64u; i++) {
		const volatile uint8_t *e = toc + 32u + i * 32u;
		uint32_t off = *(const volatile uint32_t *)(e + 0);
		uint32_t sz  = *(const volatile uint32_t *)(e + 4);
		uint16_t h0  = *(const volatile uint16_t *)(e + 12);
		uint16_t h1  = *(const volatile uint16_t *)(e + 14);
		if ((h0 == 0 && h1 == 2) || (h0 == 2 && h1 == 0)) {
			adsp_off = off; adsp_sz = sz;
			break;
		}
	}
	uint32_t ipcc_rx = b_rd(ipcc, 0x10u);
	printf("LEM ADSP: SMEM magic=%#x ver=%u nent=%u adsp_part=%#x(sz=%#x) ipcc=%#x\n",
	    magic, ver, nent, adsp_off, adsp_sz, ipcc_rx);
	if (out) {
		snprintf(out, outsz, "ADSP_OK smem_magic=%#x ver=%u nent=%u adsp_part=%#x sz=%#x ipcc=%#x\n",
		    magic, ver, nent, adsp_off, adsp_sz, ipcc_rx);
	}
	return 0;
}
#endif
