// SPDX-License-Identifier: GPL-2.0
/*
 * amvdecw: entrada unica do modulo. Mapeia a janela de registradores do
 * 3.10, liga os clocks que o vendor programa direto, aplica o overlay com os
 * nos mesonstream/vdec e chama os inits do vendor na ordem do 3.10
 * (subsys: canvas; fs: vfm; device: amstream, vdec, amvdec, tsync_pcr,
 * vh264, tsync), e por fim registra o receptor de bancada.
 */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/io.h>

int vw_io_init(void);
void vw_io_exit(void);
void vw_mem_free(void);
void vw_class_free(void);
void vw_kt_free(void);
void vw_vout_exit(void);
void vw_timers_shutdown(void);



#define VW_SUB(n) int vw_##n##_init(void); void vw_##n##_exit(void);
VW_SUB(canvas) VW_SUB(vfm) VW_SUB(amstream) VW_SUB(vdec) VW_SUB(amvdec)
VW_SUB(tsync_pcr) VW_SUB(vh264) VW_SUB(tsync) VW_SUB(video) VW_SUB(amlvideo) VW_SUB(ge2d) VW_SUB(v4l2)
VW_SUB(vmpeg12) VW_SUB(vmpeg4) VW_SUB(vvc1)
void vw_ge2d_teste_exit(void);
static void vw_ge2d_fim(void) { vw_ge2d_teste_exit(); vw_ge2d_exit(); }
int vw_video_early(void);
static int vw_video_ini(void) { int r = vw_video_early(); return r ? r : vw_video_init(); }

static const struct { int (*ini)(void); void (*fim)(void); const char *nome; } vw_subs[] = {
	{ vw_canvas_init, vw_canvas_exit, "canvas" },
	{ vw_vfm_init, vw_vfm_exit, "vfm" },
	{ vw_amstream_init, vw_amstream_exit, "amstream" },
	{ vw_vdec_init, vw_vdec_exit, "vdec" },
	{ vw_amvdec_init, vw_amvdec_exit, "amvdec" },
	{ vw_tsync_pcr_init, vw_tsync_pcr_exit, "tsync_pcr" },
	{ vw_vh264_init, vw_vh264_exit, "vh264" },
	{ vw_vmpeg12_init, vw_vmpeg12_exit, "vmpeg12" },
	{ vw_vmpeg4_init, vw_vmpeg4_exit, "vmpeg4" },
	{ vw_vvc1_init, vw_vvc1_exit, "vvc1" },
	{ vw_tsync_init, vw_tsync_exit, "tsync" },
	{ vw_video_ini, vw_video_exit, "video" },
	{ vw_amlvideo_init, vw_amlvideo_exit, "amlvideo" },
	{ vw_ge2d_init, vw_ge2d_fim, "ge2d" },
	{ vw_v4l2_init, vw_v4l2_exit, "v4l2" },
};
static int vw_nsubs;

/*
 * Clocks: o 3.10 nao tinha CCF e o vendor escreve HHI_VDEC_CLK_CNTL e os
 * gates direto. Ficam ligados o gate DOS e as fontes fclk_div3/4/5/7 que o
 * seletor do VDEC usa (IDs de meson8b-clkc.h); senao o CCF os desliga.
 */
static const unsigned int vw_clk_ids[] = { 17 /* DOS */, 6, 7, 8, 9 };
static struct clk *vw_clks[ARRAY_SIZE(vw_clk_ids)];

static void vw_clks_on(void)
{
	struct of_phandle_args a = { .args_count = 1 };
	int i;

	a.np = of_find_compatible_node(NULL, NULL, "amlogic,meson8b-clkc");
	if (!a.np) {
		pr_warn("amvdecw: clkc not found\n");
		return;
	}
	for (i = 0; i < ARRAY_SIZE(vw_clk_ids); i++) {
		a.args[0] = vw_clk_ids[i];
		vw_clks[i] = of_clk_get_from_provider(&a);
		if (IS_ERR(vw_clks[i]) || clk_prepare_enable(vw_clks[i])) {
			pr_warn("amvdecw: clock %u unavailable\n", vw_clk_ids[i]);
			if (!IS_ERR(vw_clks[i]))
				clk_put(vw_clks[i]);
			vw_clks[i] = NULL;
		}
	}
	of_node_put(a.np);
}

static void vw_clks_off(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(vw_clks); i++)
		if (vw_clks[i]) {
			clk_disable_unprepare(vw_clks[i]);
			clk_put(vw_clks[i]);
			vw_clks[i] = NULL;
		}
}

/*
 * Vendor gates with a reference count (GCLK_ref): 3.10 seeded the count from
 * the hardware (power_gate_init/GATE_INIT), which does not run here. VPU_INTR
 * (HHI_GCLK_MPEG2 bit 25) clocks the VIU vsync IRQ, which meson-drm needs:
 * with the count at 0, CLK_GATE_OFF in amstream_release cleared the bit when
 * a video ended and the DRM vblank stayed dead until reboot (clearing it
 * while vblank is on wedges the IRQ; it is often 0 at boot, so seeding from
 * the hardware is not enough). Turn it on and hold one reference forever.
 */
extern short GCLK_ref[];
#define VW_HHI_GCLK_MPEG2	0xc1104148
#define VW_GCLK_IDX_VPU_INTR	89

static void vw_gates_init(void)
{
	void __iomem *p = ioremap(VW_HHI_GCLK_MPEG2, 4);

	if (!p)
		return;
	writel(readl(p) | BIT(25), p);
	GCLK_ref[VW_GCLK_IDX_VPU_INTR] = 1;
	iounmap(p);
}

extern const char vw_dtbo_start[], vw_dtbo_end[];
static int vw_ovcs = -1;

static void vw_desfaz(void)
{
	vw_timers_shutdown();
	while (vw_nsubs > 0) {
		vw_nsubs--;
		vw_subs[vw_nsubs].fim();
	}
	vw_mem_free();
	vw_vout_exit();
	if (vw_ovcs >= 0) {
		of_overlay_remove(&vw_ovcs);
		vw_ovcs = -1;
	}
	vw_clks_off();
	vw_io_exit();
	vw_class_free();
	vw_kt_free();
}

static int __init amvdecw_init(void)
{
	int ret = vw_io_init();

	if (ret)
		goto erro;
	vw_clks_on();
	vw_gates_init();
	ret = of_overlay_fdt_apply(vw_dtbo_start, vw_dtbo_end - vw_dtbo_start,
				   &vw_ovcs, NULL);
	if (ret) {
		pr_err("amvdecw: overlay failed (%d)\n", ret);
		goto erro;
	}
	for (vw_nsubs = 0; vw_nsubs < ARRAY_SIZE(vw_subs); vw_nsubs++) {
		ret = vw_subs[vw_nsubs].ini();
		if (ret) {
			pr_err("amvdecw: init %s failed (%d)\n", vw_subs[vw_nsubs].nome, ret);
			goto erro;
		}
	}
	ret = 0;
	if (ret)
		goto erro;
	pr_info("amvdecw: amports (LibreELEC 3.10) loaded\n");
	return 0;
erro:
	vw_desfaz();
	return ret;
}

static void __exit amvdecw_exit(void)
{

	vw_desfaz();
}

module_init(amvdecw_init);
module_exit(amvdecw_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("amports (Amlogic video decoder, LibreELEC 3.10) - wrap first");
