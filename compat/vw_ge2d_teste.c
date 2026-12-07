// SPDX-License-Identifier: GPL-2.0
/*
 * Bancada do GE2D vendor: copia o quadro do buffer N do vh264 (canvas
 * 32x32, indices 128+2N / 128+2N+1) para NV12 linear em CMA, pela receita
 * da Amlogic (vh264.c ge2d_canvas_dup), e expoe em debugfs:
 *   echo N > /sys/module/amvdecw/parameters/ge2d_teste
 *   cat /sys/kernel/debug/vw_ge2d > quadro.nv12   (stride = largura do canvas)
 * Os canvas de destino vem do meson_canvas_alloc (nao colide com o meson-drm).
 */
#include <linux/module.h>
#include <linux/debugfs.h>
#include <linux/dma-mapping.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/soc/amlogic/meson-canvas.h>
#include <linux/amlogic/amports/canvas.h>
#include <linux/amlogic/ge2d/ge2d.h>
#include <linux/amlogic/ge2d/ge2d_wq.h>
#include <linux/amlogic/ge2d/bitblt.h>

static struct device *vw_tdev;
static struct meson_canvas *vw_tcanvas;
static void *vw_tbuf;
static dma_addr_t vw_tphys;
static size_t vw_tsize;
static struct debugfs_blob_wrapper vw_tblob;
static struct dentry *vw_tdent;
static unsigned long vw_tus;
static int vw_rpt = 1;
module_param_named(ge2d_rpt, vw_rpt, int, 0644);
module_param_named(ge2d_us, vw_tus, ulong, 0444);
static char vw_tinfo[96];
static char *vw_tinfo_p = vw_tinfo;
module_param_named(ge2d_info, vw_tinfo_p, charp, 0444);

static int vw_tcanvas_get(void)
{
	struct device_node *np;
	struct platform_device *pdev;

	if (vw_tcanvas)
		return 0;
	np = of_find_compatible_node(NULL, NULL, "amlogic,meson8b-canvas");
	if (!np)
		return -ENODEV;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return -EPROBE_DEFER;
	vw_tcanvas = platform_get_drvdata(pdev);
	vw_tdev = &pdev->dev;
	return vw_tcanvas ? 0 : -EPROBE_DEFER;
}

static int vw_ge2d_copia(int n)
{
	canvas_t csy, csu, cdy;
	config_para_ex_t c;
	ge2d_context_t *ctx;
	u8 dy, du;
	u32 w, h, y_i = 128 + 2 * n, u_i = 128 + 2 * n + 1;
	ktime_t t0;
	int ret;

	ret = vw_tcanvas_get();
	if (ret)
		return ret;
	canvas_read(y_i, &csy);
	canvas_read(u_i, &csu);
	w = csy.width;
	h = csy.height;
	if (!csy.addr || !w || !h)
		return -ENODATA;
	if (vw_tbuf && vw_tsize != w * h * 3 / 2) {
		dma_free_coherent(vw_tdev, vw_tsize, vw_tbuf, vw_tphys);
		vw_tbuf = NULL;
	}
	if (!vw_tbuf) {
		vw_tsize = w * h * 3 / 2;
		vw_tbuf = dma_alloc_coherent(vw_tdev, vw_tsize, &vw_tphys, GFP_KERNEL);
		if (!vw_tbuf)
			return -ENOMEM;
	}
	if (meson_canvas_alloc(vw_tcanvas, &dy))
		return -EBUSY;
	if (meson_canvas_alloc(vw_tcanvas, &du)) {
		meson_canvas_free(vw_tcanvas, dy);
		return -EBUSY;
	}
	canvas_config(dy, vw_tphys, w, h, CANVAS_ADDR_NOWRAP, CANVAS_BLKMODE_LINEAR);
	canvas_config(du, vw_tphys + w * h, w, h / 2, CANVAS_ADDR_NOWRAP, CANVAS_BLKMODE_LINEAR);
	canvas_read(dy, &cdy);

	memset(&c, 0, sizeof(c));
	c.src_planes[0].addr = csy.addr;
	c.src_planes[0].w = csy.width;
	c.src_planes[0].h = csy.height;
	c.src_planes[1].addr = csu.addr;
	c.src_planes[1].w = csu.width;
	c.src_planes[1].h = csu.height;
	c.dst_planes[0].addr = cdy.addr;
	c.dst_planes[0].w = cdy.width;
	c.dst_planes[0].h = cdy.height;
	c.src_para.canvas_index = (y_i & 0xff) | ((u_i << 8) & 0xff00);
	c.src_para.mem_type = CANVAS_TYPE_INVALID;
	c.src_para.format = GE2D_FORMAT_M24_NV21;
	c.src_para.width = w;
	c.src_para.height = h;
	/* memset deixa src2 = CANVAS_OSD0 (0): leria o OSD do vendor, que aqui nao existe */
	c.src2_para.mem_type = CANVAS_TYPE_INVALID;
	c.dst_para.canvas_index = dy | (du << 8);
	c.dst_para.mem_type = CANVAS_TYPE_INVALID;
	/* origem big-endian (como o vh264 grava); destino little-endian = NV21 linear comum */
	c.dst_para.format = GE2D_FORMAT_M24_NV21 | GE2D_LITTLE_ENDIAN;
	c.dst_para.width = w;
	c.dst_para.height = h;

	ctx = create_ge2d_work_queue();
	if (!ctx) {
		ret = -ENOMEM;
		goto out;
	}
	ret = ge2d_context_config_ex(ctx, &c);
	if (!ret && vw_rpt) {
		/* config_ex zera chfmt/cvfmt_rpt_pix (interpola o croma 420->444->420);
		 * repetir o pixel faz a copia sair bit a bit */
		ge2d_src1_gen_t *g = ge2d_wq_get_src_gen(ctx);

		g->chfmt_rpt_pix = 1;
		g->cvfmt_rpt_pix = 1;
	}
	if (!ret) {
		t0 = ktime_get();
		stretchblt_noalpha(ctx, 0, 0, w, h, 0, 0, w, h);
		vw_tus = ktime_us_delta(ktime_get(), t0);
	}
	destroy_ge2d_work_queue(ctx);
	snprintf(vw_tinfo, sizeof(vw_tinfo), "buf %d src y=%u uv=%u dst y=%u uv=%u %ux%u ret %d",
		 n, y_i, u_i, dy, du, w, h, ret);
	vw_tblob.data = vw_tbuf;
	vw_tblob.size = vw_tsize;
	if (!vw_tdent)
		vw_tdent = debugfs_create_blob("vw_ge2d", 0400, NULL, &vw_tblob);
out:
	meson_canvas_free(vw_tcanvas, du);
	meson_canvas_free(vw_tcanvas, dy);
	return ret;
}

static int vw_ge2d_teste_set(const char *val, struct kernel_param *kp)
{
	int n, ret = kstrtoint(val, 0, &n);

	if (ret)
		return ret;
	if (n < 0 || n > 31)
		return -EINVAL;
	ret = vw_ge2d_copia(n);
	return ret < 0 ? ret : 0;
}

static struct kernel_param_ops vw_ge2d_teste_ops = {
	.set = (void *)vw_ge2d_teste_set,
	.get = param_get_int,
};
static int vw_ge2d_teste_n = -1;
module_param_cb(ge2d_teste, &vw_ge2d_teste_ops, &vw_ge2d_teste_n, 0644);

void vw_ge2d_teste_exit(void)
{
	debugfs_remove(vw_tdent);
	vw_tdent = NULL;
	if (vw_tbuf)
		dma_free_coherent(vw_tdev, vw_tsize, vw_tbuf, vw_tphys);
	vw_tbuf = NULL;
}
