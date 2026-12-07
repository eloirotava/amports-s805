// SPDX-License-Identifier: GPL-2.0
/*
 * amvdecw: vout do 3.10 e a fonte de vsync do video.c.
 *
 * O HDMI e o OSD ficam com o meson-drm do mainline, que tambem e dono da
 * IRQ do VIU vsync (nao compartilhada). O video.c precisa de tres coisas:
 *  - o modo de saida: lido do encoder (ENCP, area ativa) que o DRM programou;
 *    se mudar (TV ligada, troca de resolucao), o video.c recebe o
 *    VOUT_EVENT_MODE_CHANGE que o vout do 3.10 mandaria;
 *  - ser chamado uma vez por quadro: um hrtimer na taxa do modo chama o
 *    vsync_isr dele (os registradores do VPP tem sombra travada no vsync);
 *  - modo player: com o VD1 na mistura, o OSD1 (console do DRM, opaco) sai da
 *    mistura e volta quando o video para, como o Kodi faz no LibreELEC.
 */
#include <linux/module.h>
#include <linux/hrtimer.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <linux/amlogic/vout/vinfo.h>
#include <linux/amlogic/vout/vout_notify.h>

static uint largura = 1920, altura = 1080, hz = 60;
module_param(largura, uint, 0644);	/* so se o ENCP estiver desligado */
module_param(altura, uint, 0644);
module_param(hz, uint, 0644);
static bool player = true;
module_param(player, bool, 0644);

bool to_notify_trick_wait;

#define VW_VCBUS	0xd0100000
#define ENCP_VIDEO_EN		0x1b80
#define ENCP_VIDEO_HAVON_END	0x1ba3
#define ENCP_VIDEO_HAVON_BEGIN	0x1ba4
#define ENCP_VIDEO_VAVON_BLINE	0x1ba6
#define ENCP_VIDEO_VAVON_ELINE	0x1baf
#define VPP_MISC		0x1d26
#define VPP_VD1_POSTBLEND	BIT(10)
#define VPP_OSD1_POSTBLEND	BIT(12)

static void __iomem *vw_vc;
static DEFINE_SPINLOCK(vw_vlock);

static u32 vw_rd(u32 r) { return readl(vw_vc + (r << 2)); }
static void vw_wr(u32 r, u32 v) { writel(v, vw_vc + (r << 2)); }

static vinfo_t vw_vinfo;
static u32 vw_w, vw_h;

static void vw_le_modo(u32 *w, u32 *h)
{
	*w = largura;
	*h = altura;
	if (vw_vc && (vw_rd(ENCP_VIDEO_EN) & 1)) {
		u32 lw = vw_rd(ENCP_VIDEO_HAVON_END) - vw_rd(ENCP_VIDEO_HAVON_BEGIN) + 1;
		u32 lh = vw_rd(ENCP_VIDEO_VAVON_ELINE) - vw_rd(ENCP_VIDEO_VAVON_BLINE) + 1;

		if (lw >= 320 && lw <= 4096 && lh >= 200 && lh <= 2160) {
			*w = lw;
			*h = lh;
		}
	}
}

const vinfo_t *get_current_vinfo(void)
{
	u32 w, h;

	vw_le_modo(&w, &h);
	vw_w = w;
	vw_h = h;
	vw_vinfo.name = "vw";
	vw_vinfo.mode = h >= 1080 ? VMODE_1080P : h >= 720 ? VMODE_720P :
			h >= 576 ? VMODE_576P : VMODE_480P;
	vw_vinfo.width = w;
	vw_vinfo.height = h;
	vw_vinfo.field_height = h;
	/* proporcao do modo (pixels quadrados), nao 16:9 fixo */
	vw_vinfo.aspect_ratio_num = w;
	vw_vinfo.aspect_ratio_den = h;
	vw_vinfo.sync_duration_num = hz;
	vw_vinfo.sync_duration_den = 1;
	return &vw_vinfo;
}

static struct notifier_block *vw_nb;

int vout_register_client(struct notifier_block *nb) { vw_nb = nb; return 0; }
int vout_unregister_client(struct notifier_block *nb)
{
	if (vw_nb == nb)
		vw_nb = NULL;
	return 0;
}

static void vw_modo_work(struct work_struct *w)
{
	if (vw_nb) {
		const vinfo_t *v = get_current_vinfo();

		pr_info("amvdecw: modo de saida %ux%u@%u\n", v->width, v->height, hz);
		vw_nb->notifier_call(vw_nb, VOUT_EVENT_MODE_CHANGE, NULL);
	}
}
static DECLARE_WORK(vw_modo_wk, vw_modo_work);

static struct hrtimer vw_vs;
static irq_handler_t vw_vs_fn;
static void *vw_vs_dev;
static int vw_vs_irq;
static unsigned long vw_vs_n;
module_param_named(vsyncs, vw_vs_n, ulong, 0444);
static bool vw_osd_tirado;

static void vw_player(void)
{
	u32 m = vw_rd(VPP_MISC);

	if (player && (m & VPP_VD1_POSTBLEND)) {
		if (m & VPP_OSD1_POSTBLEND) {
			vw_wr(VPP_MISC, m & ~VPP_OSD1_POSTBLEND);
			vw_osd_tirado = true;
		}
	} else if (vw_osd_tirado) {
		vw_wr(VPP_MISC, m | VPP_OSD1_POSTBLEND);
		vw_osd_tirado = false;
	}
}

static enum hrtimer_restart vw_vs_tick(struct hrtimer *t)
{
	unsigned long f;

	vw_vs_n++;
	vw_vs_fn(vw_vs_irq, vw_vs_dev);
	spin_lock_irqsave(&vw_vlock, f);
	vw_player();
	spin_unlock_irqrestore(&vw_vlock, f);
	if (!(vw_vs_n & 31)) {
		u32 w, h;

		vw_le_modo(&w, &h);
		if (w != vw_w || h != vw_h)
			schedule_work(&vw_modo_wk);
	}
	hrtimer_forward_now(t, ns_to_ktime(NSEC_PER_SEC / (hz ? hz : 60)));
	return HRTIMER_RESTART;
}

int vw_request_irq(unsigned int irq, irq_handler_t fn, unsigned long fl,
		   const char *nome, void *dev)
{
	if (!strcmp(nome, "vsync")) {
		if (!vw_vc)
			vw_vc = ioremap(VW_VCBUS, 0x10000);
		if (!vw_vc)
			return -ENOMEM;
		get_current_vinfo();
		vw_vs_fn = fn;
		vw_vs_dev = dev;
		vw_vs_irq = irq;
		hrtimer_setup(&vw_vs, vw_vs_tick, CLOCK_MONOTONIC, HRTIMER_MODE_REL_HARD);
		hrtimer_start(&vw_vs, ns_to_ktime(NSEC_PER_SEC / hz), HRTIMER_MODE_REL_HARD);
		pr_info("amvdecw: vsync por hrtimer a %u Hz, saida %ux%u\n", hz, vw_w, vw_h);
		return 0;
	}
	return request_irq(irq, fn, fl, nome, dev);
}

void vw_free_irq(unsigned int irq, void *dev)
{
	if (vw_vs_fn && dev == vw_vs_dev) {
		hrtimer_cancel(&vw_vs);
		cancel_work_sync(&vw_modo_wk);
		vw_vs_fn = NULL;
		if (vw_osd_tirado) {
			vw_wr(VPP_MISC, vw_rd(VPP_MISC) | VPP_OSD1_POSTBLEND);
			vw_osd_tirado = false;
		}
		return;
	}
	free_irq(irq, dev);
}

/* o ioremap do VCBUS sai junto com o modulo */
void vw_vout_exit(void)
{
	if (vw_vc) {
		iounmap(vw_vc);
		vw_vc = NULL;
	}
}

/* modo e taxa de saida sao do meson-drm: o video.c so le o modo atual */
int set_current_vmode(vmode_t m) { return 0; }
int set_vframe_rate_hint(int d) { return 0; }
int set_vframe_rate_end_hint(void) { return 0; }

/* clock da VPU e do CCF/meson-drm; o vpu.c do vendor entra com estes dois
 * renomeados (Kbuild) e so a parte de memoria (switch_vpu_mem_pd_vmod) vale */
int request_vpu_clk_vmod(unsigned int vclk, unsigned int vmod) { return 0; }
int release_vpu_clk_vmod(unsigned int vmod) { return 0; }

/* vdin (captura) nao existe aqui */
struct vdin_v4l2_ops_s;
void *get_vdin_v4l2_ops(void) { return NULL; }

/* so no caminho de clock do vpu.c, que nao e chamado aqui */
typedef int (*vw_exl_fn)(void *);
int try_exclu_cpu_exe(vw_exl_fn f, void *p) { return -1; }
