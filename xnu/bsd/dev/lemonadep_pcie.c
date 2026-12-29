/*
 * OnePlus 9 Pro (lemonadep / SM8350) PCIe0 + QCA6490 (17cb:1103) bring-up.
 * Register layout, RPMh rails, GPIOs, and 75-step QMP PHY sequence are from
 * stock dtb_0.dts (qcom,pcie@1c00000 + qcom,cnss-qca6490) and Linux gcc-sm8350.c.
 * Triggered on-demand via UDP 5141 "WIFI" command or boot-arg lem_wifi=1.
 */
#if defined(ARM64_BOARD_CONFIG_LEMONADEP)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>
#include "lemonadep_pcie_phy.h"

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern int sweet_rpmh_vreg_enable(const char *res, unsigned mv);

#define GCC_PA    0x00100000ull
#define TLMM_PA   0x0f100000ull
#define PARF_PA   0x01c00000ull
#define PHY_PA    0x01c06000ull
#define DBI_PA    0x60000000ull
#define ATU_PA    0x60001000ull
#define CONF_PA   0x60100000ull
#define BAR_PA    0x60400000ull

#define GPIO_WLAN_EN   64u
#define GPIO_BT_EN     65u
#define GPIO_PERST     94u
#define GPIO_CLKREQ    95u
#define GPIO_WAKE      96u

#define BIT(n) (1u << (n))

static inline uint32_t p_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static inline void p_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile("dsb osh" ::: "memory");
}

static void p_upd(vm_offset_t base, uint32_t off, uint32_t clr, uint32_t set)
{
	uint32_t v = p_rd(base, off);
	p_wr(base, off, (v & ~clr) | set);
}

static int p_wait(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t want, unsigned us_max)
{
	uint32_t v = 0;
	for (unsigned us = 0; us < us_max; us += 10) {
		v = p_rd(base, off);
		if ((v & mask) == want) return 0;
		delay(10);
	}
	printf("LEM WIFI: timeout off=0x%x val=0x%x mask=0x%x want=0x%x\n", off, v, mask, want);
	return ETIMEDOUT;
}

static void p_gpio_out(vm_offset_t tlmm, unsigned pin, bool high, uint32_t cfg)
{
	p_upd(tlmm, pin * 0x1000u + 4u, BIT(1), high ? BIT(1) : 0u);
	p_upd(tlmm, pin * 0x1000u, 0x3ffu, cfg | BIT(9));
}

static int p_rcg_xo(vm_offset_t gcc, uint32_t cmd)
{
	/* 19.2 MHz BI_TCXO (src=0), div=1 */
	p_upd(gcc, cmd + 4u, 0x371fu, 1u);
	p_upd(gcc, cmd, 0u, 1u);
	return p_wait(gcc, cmd, 1u, 0u, 10000u);
}

static int p_outbound(vm_offset_t atu, unsigned idx, uint32_t type, uint32_t start, uint32_t end, uint32_t target)
{
	uint32_t a = idx * 0x200u;
	p_wr(atu, a + 4u, 0);
	p_wr(atu, a + 0u, type);
	p_wr(atu, a + 8u, start);
	p_wr(atu, a + 12u, 0);
	p_wr(atu, a + 16u, end);
	p_wr(atu, a + 20u, target);
	p_wr(atu, a + 24u, 0);
	p_wr(atu, a + 4u, BIT(31));
	return p_wait(atu, a + 4u, BIT(31), BIT(31), 2000u);
}

int lemonadep_pcie_probe(char *out, size_t outsz);

int
lemonadep_pcie_probe(char *out, size_t outsz)
{
	static bool mapped = false;
	static vm_offset_t gcc, tlmm, parf, phy, dbi, atu, conf, bar;

	if (!mapped) {
		gcc  = ml_io_map(GCC_PA,  0xa0000);
		tlmm = ml_io_map(TLMM_PA, 0x100000);
		parf = ml_io_map(PARF_PA, 0x4000);
		phy  = ml_io_map(PHY_PA,  0x2000);
		dbi  = ml_io_map(DBI_PA,  0x2000);
		atu  = ml_io_map(ATU_PA,  0x1000);
		conf = ml_io_map(CONF_PA, 0x2000);
		bar  = ml_io_map(BAR_PA,  0x10000);
		if (!gcc || !tlmm || !parf || !phy || !dbi || !atu || !conf || !bar) {
			if (out) snprintf(out, outsz, "WIFI ERR: ml_io_map failed\n");
			return ENOMEM;
		}
		mapped = true;
	}

	printf("LEM WIFI: [1] Asserting PERST (GPIO94) low & enabling RPMh rails...\n");
	p_gpio_out(tlmm, GPIO_PERST, false, 1u);
	delay(1000);

	static const struct { const char *name; unsigned mv; } rails[] = {
		{ "ldob5",  880 },  /* PCIe0 0.9V */
		{ "ldob6",  1200 }, /* PCIe0 1.2V */
		{ "smpe2",  950 },  /* QCA6490 AON */
		{ "smpb11", 950 },  /* QCA6490 DIG */
		{ "smpb10", 1800 }, /* QCA6490 IO */
		{ "smpc1",  1880 }, /* QCA6490 RFA1 */
		{ "smpb12", 1350 }, /* QCA6490 RFA2 */
		{ "ldoe7",  2800 }, /* QCA6490 ANT_SW */
	};
	for (unsigned i = 0; i < sizeof(rails) / sizeof(rails[0]); i++) {
		int e = sweet_rpmh_vreg_enable(rails[i].name, rails[i].mv);
		printf("LEM WIFI: rail %s %umV -> err=%d\n", rails[i].name, rails[i].mv, e);
		if (e != 0) {
			if (out) snprintf(out, outsz, "WIFI ERR: rail %s failed (%d)\n", rails[i].name, e);
			return e;
		}
	}

	/* Configure CLKREQ (GPIO95 func1 pull-up), WAKE (GPIO96 input pull-up), WLAN_EN (GPIO64 high) */
	p_upd(tlmm, GPIO_CLKREQ * 0x1000u, 0x3ffu, 7u);
	p_upd(tlmm, GPIO_WAKE   * 0x1000u, 0x3ffu, 3u);
	p_gpio_out(tlmm, GPIO_WLAN_EN, true, 3u | (7u << 6));
	delay(2000);

	printf("LEM WIFI: [2] Enabling SM8350 GCC PCIe0 GDSC + clocks...\n");
	p_upd(gcc, 0x6b004u, 7u, 0u); /* gcc_pcie_0_gdsc */
	delay(10);
	int err = p_wait(gcc, 0x6b004u, BIT(31), BIT(31), 10000u);
	if (err) {
		if (out) snprintf(out, outsz, "WIFI ERR: pcie0 gdsc timeout (0x%x)\n", p_rd(gcc, 0x6b004u));
		return err;
	}
	err = p_rcg_xo(gcc, 0x6b058u); /* gcc_pcie_0_aux_clk_src */
	if (err) { if (out) snprintf(out, outsz, "WIFI ERR: aux_clk_src\n"); return err; }
	err = p_rcg_xo(gcc, 0x6b03cu); /* gcc_pcie_0_phy_rchng_clk_src */
	if (err) { if (out) snprintf(out, outsz, "WIFI ERR: phy_rchng_clk_src\n"); return err; }

	/* Enable clkref + AggreNOC + DDRSS + PCIe0 branch clocks */
	p_upd(gcc, 0x8c004u, 0u, 1u); /* gcc_pcie_0_clkref_en */
	p_upd(gcc, 0x52000u, 0u, BIT(12) | BIT(18) | BIT(19)); /* aggre_noc_pcie_0, pcie_tbu, ddrss_pcie_sf_tbu */
	p_upd(gcc, 0x6b01cu, 0x6000u, 0u);
	p_upd(gcc, 0x6b014u, 0x6002u, 0u);
	p_upd(gcc, 0x6b024u, BIT(1), 0u);
	p_upd(gcc, 0x6b030u, 0x6000u, 0u);
	p_upd(gcc, 0x52008u, 0u, 0x2fu); /* slv_axi, mstr_axi, cfg_ahb, aux, slv_q2a (all except pipe BIT(4)) */
	static const uint32_t gates[] = { 0x6b010u, 0x6b014u, 0x6b01cu, 0x6b024u, 0x6b028u };
	for (unsigned i = 0; i < sizeof(gates) / sizeof(gates[0]); i++) {
		err = p_wait(gcc, gates[i], BIT(31), 0u, 10000u);
		if (err) {
			if (out) snprintf(out, outsz, "WIFI ERR: clk gate 0x%x timeout (0x%x)\n", gates[i], p_rd(gcc, gates[i]));
			return err;
		}
	}

	/* Pulse PCIe0 core & PHY BCR resets */
	static const uint32_t bcr[] = { 0x6b000u, 0x6c01cu };
	for (unsigned i = 0; i < 2; i++) {
		p_upd(gcc, bcr[i], 0u, 1u);
		delay(1000);
		p_upd(gcc, bcr[i], 1u, 0u);
	}
	delay(1000);

	printf("LEM WIFI: [3] Configuring PARF + 75-step stock SM8350 QMP PHY...\n");
	p_wr(parf, 0x1000u, 4u); /* Root Complex */
	p_upd(parf, 0x40u, 1u, 0u);
	p_wr(parf, 0x350u, 0u);
	p_wr(parf, 0x00u, 0x365eu);
	p_upd(parf, 0x174u, 0u, BIT(4));
	p_wr(parf, 0x22cu, 0u);
	p_wr(parf, 0x358u, 0x04000000u);
	p_upd(parf, 0x1a8u, 0u, BIT(31));

	for (unsigned i = 0; i < sizeof(lem_pcie0_phy_seq) / sizeof(lem_pcie0_phy_seq[0]); i++) {
		p_wr(phy, lem_pcie0_phy_seq[i].off, lem_pcie0_phy_seq[i].val);
		if (lem_pcie0_phy_seq[i].delay_us) delay(lem_pcie0_phy_seq[i].delay_us);
	}
	delay(1000);

	/* Select PHY pipe clock mux & enable PIPE clock */
	p_wr(gcc, 0x6b054u, 0u); /* gcc_pcie_0_pipe_clk_src = PHY pipe */
	p_upd(gcc, 0x52008u, 0u, BIT(4)); /* gcc_pcie_0_pipe_clk */
	err = p_wait(phy, 0x214u, BIT(6), 0u, 100000u); /* qcom,phy-status-offset=0x214 bit 6 */
	if (err) {
		if (out) snprintf(out, outsz, "WIFI ERR: PHY status 0x214=0x%x timeout\n", p_rd(phy, 0x214u));
		return err;
	}
	printf("LEM WIFI: [4] PHY READY (0x214=0x%x)! Releasing PERST & training link...\n", p_rd(phy, 0x214u));

	delay(10000); /* ep-latency = 10ms */
	p_gpio_out(tlmm, GPIO_PERST, true, 1u);
	delay(2000);

	p_upd(dbi, 0x80cu, 0x1f00u, 0x100u);
	p_wr(dbi, 0x8a8u, 0x20u);
	p_upd(dbi, 0x890u, BIT(0), 0u);
	p_upd(dbi, 0x8bcu, 0u, BIT(0));
	p_wr(dbi, 0x154u, 0x55555555u);
	p_upd(dbi, 0x8bcu, BIT(0), 0u);
	p_upd(dbi, 0xa0u, 0xfu, 2u); /* Gen2 x1 */
	uint32_t ctrl = p_rd(dbi, 0x78u);
	p_wr(dbi, 0x78u, (ctrl & 0xffffu) & ~0x7000u);
	p_upd(parf, 0x1b0u, 0u, BIT(8)); /* LTSSM_EN */

	err = p_wait(dbi, 0xf28u, BIT(10), BIT(10), 100000u);
	if (err) {
		if (out) snprintf(out, outsz, "WIFI ERR: LTSSM XMLH link down (elbi=0x%x lnk=0x%x)\n",
		    p_rd(dbi, 0xf28u), p_rd(dbi, 0x80u));
		return err;
	}
	err = p_wait(dbi, 0x80u, BIT(29), BIT(29), 100000u);
	if (err) {
		if (out) snprintf(out, outsz, "WIFI ERR: DLL link inactive (lnk=0x%x)\n", p_rd(dbi, 0x80u));
		return err;
	}
	uint32_t lnk = p_rd(dbi, 0x80u);
	printf("LEM WIFI: [5] PCIE0 LINK UP! lnk_sts=0x%x (Gen%u x%u)\n",
	    lnk, (lnk >> 16) & 0xfu, (lnk >> 20) & 0x3fu);

	p_wr(dbi, 0x18u, 0x00010100u);
	p_wr(dbi, 0x20u, 0x60506040u); /* 2 MiB window 0x60400000..0x605fffff */
	p_wr(dbi, 0xb40u, 0x14u);
	err = p_outbound(atu, 0, 4u, (uint32_t)CONF_PA, (uint32_t)CONF_PA + 0xfffu, 0x01000000u);
	if (err) { if (out) snprintf(out, outsz, "WIFI ERR: ATU CFG0 failed\n"); return err; }

	uint32_t pci_id = 0xffffffffu;
	for (unsigned i = 0; i < 500; i++) {
		pci_id = p_rd(conf, 0u);
		if (pci_id != 0xffffffffu && pci_id != 0u) break;
		delay(1000);
	}
	printf("LEM WIFI: [6] Endpoint PCI ID = 0x%08x (expect 0x110317cb QCA6490)\n", pci_id);
	if ((pci_id & 0xffffu) != 0x17cbu) {
		if (out) snprintf(out, outsz, "WIFI ERR: unexpected PCI ID 0x%08x\n", pci_id);
		return ENODEV;
	}

	/* Map BAR0 with bus mastering DISABLED (safe read-only MHI/BHI probe!) */
	uint32_t cmd = p_rd(conf, 4u);
	uint32_t bar0 = p_rd(conf, 0x10u);
	p_wr(conf, 4u, ((cmd & 0xffffu) & ~7u) | BIT(10));
	/* Probe actual QCA6490 BAR0 size */
	p_wr(conf, 0x10u, 0xffffffffu);
	uint32_t bar0_mask = p_rd(conf, 0x10u);
	uint32_t bar0_size = ~(bar0_mask & ~15u) + 1u;
	/* Zero PARF BDF-to-SID table (256 entries) */
	for (unsigned i = 0; i < 256u; i++) {
		p_wr(parf, 0x2000u + 4u * i, 0u);
	}
	p_wr(conf, 0x10u, (uint32_t)BAR_PA | (bar0 & 15u));
	if ((bar0 & 6u) == 4u) p_wr(conf, 0x14u, 0u);
	uint32_t bar0_rb = p_rd(conf, 0x10u);
	uint32_t win_sz = (bar0_size >= 0x100000u && bar0_size <= 0x200000u) ? bar0_size : 0x200000u;
	err = p_outbound(atu, 1, 0u, (uint32_t)BAR_PA, (uint32_t)BAR_PA + win_sz - 1u, (uint32_t)BAR_PA);
	if (err) { if (out) snprintf(out, outsz, "WIFI ERR: ATU BAR0 failed\n"); return err; }
	p_wr(dbi, 4u, 2u);
	p_wr(conf, 4u, ((cmd & 0xffffu) & ~7u) | 2u | BIT(10));
	delay(1000);

	uint32_t mhiver = p_rd(bar, 0x08u);
	uint32_t bhi_off = p_rd(bar, 0x28u);
	uint32_t bhie_off = p_rd(bar, 0x2cu);
	uint32_t bhi_ee = (bhi_off != 0xffffffffu && bhi_off < 0x100000u) ? p_rd(bar, bhi_off + 0x28u) : 0xffffffffu;
	printf("LEM WIFI: [7] BAR0 sz=0x%x rb=0x%x cmd=0x%x mhiver=0x%x bhi=0x%x bhie=0x%x ee=0x%x\n",
	    bar0_size, bar0_rb, p_rd(conf, 4u), mhiver, bhi_off, bhie_off, bhi_ee);
	if (out) {
		snprintf(out, outsz, "WIFI_OK pci=0x%08x lnk=Gen%ux%u mhiver=0x%x bhi=0x%x ee=0x%x\n",
		    pci_id, (lnk >> 16) & 0xfu, (lnk >> 20) & 0x3fu, mhiver, bhi_off, bhi_ee);
	}
	return 0;
}

int lemonadep_smmu_probe(char *out, size_t outsz);

int
lemonadep_smmu_probe(char *out, size_t outsz)
{
	static vm_offset_t smmu;
	if (!smmu) smmu = ml_io_map(0x15000000ull, 0x100000);
	if (!smmu) {
		if (out) snprintf(out, outsz, "SMMU ERR: io_map failed\n");
		return ENOMEM;
	}
	uint32_t scr0 = p_rd(smmu, 0x000u);
	uint32_t idr0 = p_rd(smmu, 0x020u);
	uint32_t idr1 = p_rd(smmu, 0x024u);
	uint32_t matches = idr0 & 0xffu;
	uint32_t contexts = idr1 & 0xffu;
	uint32_t page = (idr1 >> 31) ? 0x10000u : 0x1000u;
	uint32_t pages = 2u << ((idr1 >> 28) & 7u);
	bool used[128] = { false };
	int free_smr = -1, sid_hit = -1;
	uint32_t used_smr = 0;
	for (uint32_t n = 0; n < matches && n < 128u; n++) {
		uint32_t smr = p_rd(smmu, 0x800u + 4u * n);
		uint32_t s2cr = p_rd(smmu, 0xc00u + 4u * n);
		if (smr >> 31) {
			used_smr++;
			if ((s2cr & 0xffu) < 128u) used[s2cr & 0xffu] = true;
			uint32_t sid = smr & 0x7fffu, mask = (smr >> 16) & 0x7fffu;
			if (((sid ^ 0x1c01u) & ~mask) == 0) sid_hit = (int)n;
		} else if (free_smr < 0) {
			free_smr = (int)n;
		}
	}
	int free_cb = -1;
	for (uint32_t c = 0; c < contexts && c < 128u; c++) {
		if (!used[c]) {
			uint32_t cb_off = (pages + c) * page;
			if (cb_off + 0x100u <= 0x100000u) {
				uint32_t sctlr = p_rd(smmu, cb_off + 0x00u);
				if (!(sctlr & 1u)) { free_cb = (int)c; break; }
			}
		}
	}
	printf("LEM SMMU: scr0=%#x idr0=%#x idr1=%#x page=%#x pages=%u smr=%u/%u free_smr=%d free_cb=%d sid1c01=%d\n",
	    scr0, idr0, idr1, page, pages, used_smr, matches, free_smr, free_cb, sid_hit);
	if (out) {
		snprintf(out, outsz, "SMMU_OK page=%#x pages=%u smr=%u/%u free_smr=%d free_cb=%d sid1c01=%d\n",
		    page, pages, used_smr, matches, free_smr, free_cb, sid_hit);
	}
	return 0;
}

#endif

#include "lemonadep_bt.c"
