// SPDX-License-Identifier: GPL-2.0
/*
 * amvdecw: decodificador V4L2 M2M stateful (H.264 -> NV12/NV21) sobre o
 * amports vendor, sem tocar no fonte dele:
 *   entrada: /dev/amstream_vbuf aberto no kernel (VFORMAT/SYNCENABLE/PORT_INIT,
 *            SYSINFO = global amstream_dec_info), bitstream pelo esparser por
 *            endereco fisico (patches/0002), PTS por es_vpts_checkin_us64;
 *   saida:   receptor vfm "amv4l2w" no lugar do amvideo (/sys/class/vfm/map,
 *            so durante o streaming); o GE2D copia o canvas 32x32 do vh264
 *            direto no buffer CAPTURE (dma-contig).
 * Uma instancia por vez (o amstream vendor e unico).
 */
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>
#include <linux/dma-mapping.h>
#include <linux/soc/amlogic/meson-canvas.h>
#include <media/v4l2-device.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-event.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-dma-contig.h>
#include <linux/amlogic/amports/amstream.h>
#include <linux/amlogic/amports/vformat.h>
#include <linux/amlogic/amports/canvas.h>
#include <linux/amlogic/amports/vframe.h>
#include <linux/amlogic/amports/vframe_provider.h>
#include <linux/amlogic/amports/vframe_receiver.h>
#include <linux/amlogic/ge2d/ge2d.h>
#include <linux/amlogic/ge2d/ge2d_wq.h>
#include <linux/amlogic/ge2d/bitblt.h>
#include "streambuf.h"

#define VW_NOME		"amv4l2w"
#define VW_OUT_TAM	(1024 * 1024)
#define VW_DRENO_MS	1000
#define VW_EOS_TAM	(64 * 1024)
#define VW_BNC_TAM	(64 * 1024)	/* FETCHBUF_SIZE do vendor */
#define VW_IDR_TAM	(512 * 1024)
/* PTS sentinela dos IDRs repetidos no dreno (nunca vem do usuario) */
#define VW_SENT_US	0x7ffffffffff0ULL
/*
 * Depois de um seek o ffmpeg manda PTS negativos (quadros antes do ponto
 * pedido); o ptsserv do vendor so lida com positivos. Desloca 1000 s.
 */
#define VW_PTS_BIAS_US	1000000000LL

/* vendor (mesmo .ko) */
extern struct dec_sysinfo amstream_dec_info;
stream_buf_t *get_buf_by_type(u32 type);
u32 stbuf_space(struct stream_buf_s *buf);
s32 es_vpts_checkin_us64(struct stream_buf_s *buf, u64 us64);
void tsync_set_enable(int enable);
ssize_t vw_esparser_write_phys(struct stream_buf_s *stbuf, u32 phys, size_t count);

static int vw_dbg;
module_param_named(v4l2_dbg, vw_dbg, int, 0644);
/* CAPTURE minimo anunciado: o Kodi segura quadros na GPU; poucos = reuso cedo */
static int vw_min_cap = 4;
/*
 * Bytes maximos adiantados no anel do ES. Com o anel cheio (ffmpeg/Kodi
 * alimentam adiantado), o vh264 corrompia 7-25% dos quadros (macroblocos,
 * nao deterministico); 256 KB ainda corrompe, 64/128 KB = 100% igual ao
 * software, sem perder velocidade. O vplay, pacing pela exibicao, fica baixo.
 */
static int vw_nivel_max = 64 * 1024;
module_param_named(v4l2_nivel_max, vw_nivel_max, int, 0644);
module_param_named(v4l2_min_cap, vw_min_cap, int, 0644);
static int vw_rate = 96000 / 24;
module_param_named(v4l2_rate, vw_rate, int, 0644);
static unsigned long vw_quadros, vw_ge2d_us_max;
module_param_named(v4l2_quadros, vw_quadros, ulong, 0444);
module_param_named(v4l2_ge2d_us_max, vw_ge2d_us_max, ulong, 0444);

struct vw_fmt { u32 fourcc; int ge2d; };
static const struct vw_fmt vw_cap_fmts[] = {
	{ V4L2_PIX_FMT_NV12, GE2D_FORMAT_M24_NV12 | GE2D_LITTLE_ENDIAN },
	{ V4L2_PIX_FMT_NV21, GE2D_FORMAT_M24_NV21 | GE2D_LITTLE_ENDIAN },
};

struct vw_dev {
	struct v4l2_device v4l2;
	struct video_device vdev;
	struct v4l2_m2m_dev *m2m;
	struct device *dev;
	struct meson_canvas *canvas;
	struct mutex lock;
	struct vw_ctx *ativo;
};

struct vw_ctx {
	struct v4l2_fh fh;
	struct vw_dev *d;
	u32 w, h, bpl;
	const struct vw_fmt *cap;
	struct v4l2_ctrl_handler ctrls;
	/* sessao do amstream */
	struct file *as;
	struct stream_buf_s *vbuf;
	ge2d_context_t *ge2d;
	u8 cy, cuv;
	bool rodando, cap_on, drenando, eos_enviado, fim;
	struct vframe_receiver_s recv;
	struct workqueue_struct *wq;
	struct delayed_work alimenta;
	struct work_struct copia;
	struct delayed_work dreno;
	void *eos_buf;
	dma_addr_t eos_phys;
	/* inicio do stream (SPS/PPS/IDR): reenviado no dreno p/ esvaziar o DPB */
	void *idr_buf;
	void *bnc_buf;		/* copia do bloco do OUTPUT que o parser le */
	dma_addr_t bnc_phys;
	dma_addr_t idr_phys;
	u32 idr_len;
	bool idr_ok;
	u32 alim_off;	/* bytes do OUTPUT atual ja aceitos pelo parser */
};

static struct vw_dev *vw_d;

static inline struct vw_ctx *fh2ctx(struct file *f)
{
	return container_of(f->private_data, struct vw_ctx, fh);
}

/* ---------- vfm map ---------- */
/*
 * Abre arquivos do kernel (sysfs do vfm, amstream) num kworker: tem raiz e
 * credenciais do kernel. O processo que usa o V4L2 pode ser usuario comum
 * (Kodi) ou estar saindo (release em do_exit, ja sem fs_struct).
 */
struct vw_abre_req {
	struct work_struct w;
	const char *nome;
	int flags;
	struct file *f;
};

static void vw_abre_fn(struct work_struct *w)
{
	struct vw_abre_req *r = container_of(w, struct vw_abre_req, w);

	r->f = filp_open(r->nome, r->flags, 0);
}

static struct file *vw_abre(const char *nome, int flags)
{
	struct vw_abre_req r = { .nome = nome, .flags = flags };

	INIT_WORK_ONSTACK(&r.w, vw_abre_fn);
	queue_work(system_unbound_wq, &r.w);
	flush_work(&r.w);
	destroy_work_on_stack(&r.w);
	return r.f;
}

static int vw_vfm_map(const char *cmd)
{
	struct file *f = vw_abre("/sys/class/vfm/map", O_WRONLY);
	loff_t pos = 0;
	ssize_t r;

	if (IS_ERR(f))
		return PTR_ERR(f);
	r = kernel_write(f, cmd, strlen(cmd), &pos);
	filp_close(f, NULL);
	return r < 0 ? r : 0;
}

/* ---------- saida: vfm -> GE2D -> CAPTURE ---------- */
static int vw_ge2d(struct vw_ctx *c, struct vframe_s *vf, dma_addr_t dst)
{
	canvas_t csy, csu, cdy;
	config_para_ex_t g;
	ge2d_src1_gen_t *gen;
	u32 yi = vf->canvas0Addr & 0xff, ui = (vf->canvas0Addr >> 8) & 0xff;
	u32 w = min(vf->width, c->w), h = min(vf->height, c->h);
	ktime_t t0 = ktime_get();
	unsigned long us;

	canvas_read(yi, &csy);
	canvas_read(ui, &csu);
	canvas_config(c->cy, dst, c->bpl, c->h, CANVAS_ADDR_NOWRAP, CANVAS_BLKMODE_LINEAR);
	canvas_config(c->cuv, dst + c->bpl * c->h, c->bpl, c->h / 2,
		      CANVAS_ADDR_NOWRAP, CANVAS_BLKMODE_LINEAR);
	canvas_read(c->cy, &cdy);

	memset(&g, 0, sizeof(g));
	g.src_planes[0].addr = csy.addr;
	g.src_planes[0].w = csy.width;
	g.src_planes[0].h = csy.height;
	g.src_planes[1].addr = csu.addr;
	g.src_planes[1].w = csu.width;
	g.src_planes[1].h = csu.height;
	g.dst_planes[0].addr = cdy.addr;
	g.dst_planes[0].w = cdy.width;
	g.dst_planes[0].h = cdy.height;
	g.src_para.canvas_index = yi | (ui << 8);
	g.src_para.mem_type = CANVAS_TYPE_INVALID;
	g.src_para.format = GE2D_FORMAT_M24_NV21;
	g.src_para.width = w;
	g.src_para.height = h;
	g.src2_para.mem_type = CANVAS_TYPE_INVALID;
	g.dst_para.canvas_index = c->cy | (c->cuv << 8);
	g.dst_para.mem_type = CANVAS_TYPE_INVALID;
	g.dst_para.format = c->cap->ge2d;
	g.dst_para.width = w;
	g.dst_para.height = h;
	if (ge2d_context_config_ex(c->ge2d, &g) < 0)
		return -EIO;
	gen = ge2d_wq_get_src_gen(c->ge2d);
	gen->chfmt_rpt_pix = 1;
	gen->cvfmt_rpt_pix = 1;
	stretchblt_noalpha(c->ge2d, 0, 0, w, h, 0, 0, w, h);
	us = ktime_us_delta(ktime_get(), t0);
	if (us > vw_ge2d_us_max)
		vw_ge2d_us_max = us;
	return 0;
}

static void vw_cap_last(struct vw_ctx *c)
{
	static const struct v4l2_event ev = { .type = V4L2_EVENT_EOS };
	struct vb2_v4l2_buffer *dst = v4l2_m2m_dst_buf_remove(c->fh.m2m_ctx);

	pr_info(VW_NOME ": LAST (%s)\n", dst ? "buffer" : "sem buffer, espera QBUF");
	if (!dst) {
		c->fim = true;	/* o proximo QBUF de CAPTURE sai como LAST */
		return;
	}
	vb2_set_plane_payload(&dst->vb2_buf, 0, 0);
	dst->flags |= V4L2_BUF_FLAG_LAST;
	v4l2_m2m_buf_done(dst, VB2_BUF_STATE_DONE);
	v4l2_event_queue_fh(&c->fh, &ev);
	c->drenando = false;
	c->fim = false;
}

static void vw_copia_fn(struct work_struct *w)
{
	struct vw_ctx *c = container_of(w, struct vw_ctx, copia);
	struct vb2_v4l2_buffer *dst;
	struct vframe_s *vf;

	if (c->fim) {
		vw_cap_last(c);
		return;
	}
	while (c->rodando && c->cap_on) {
		dst = v4l2_m2m_next_dst_buf(c->fh.m2m_ctx);
		if (!dst)
			break;
		vf = vf_peek(VW_NOME);
		if (!vf)
			break;
		vf = vf_get(VW_NOME);
		if (!vf)
			break;
		if (vf->pts_us64 == VW_SENT_US) {
			/* IDR do dreno: todos os quadros reais ja sairam */
			vf_put(vf, VW_NOME);
			if (c->drenando) {
				pr_info(VW_NOME ": sentinela, fim do dreno\n");
				vw_cap_last(c);
			}
			continue;
		}
		dst = v4l2_m2m_dst_buf_remove(c->fh.m2m_ctx);
		if (vw_ge2d(c, vf, vb2_dma_contig_plane_dma_addr(&dst->vb2_buf, 0)) == 0) {
			vb2_set_plane_payload(&dst->vb2_buf, 0, c->bpl * c->h * 3 / 2);
			dst->vb2_buf.timestamp = (u64)(((s64)vf->pts_us64 - VW_PTS_BIAS_US) * 1000);
			dst->field = V4L2_FIELD_NONE;
			v4l2_m2m_buf_done(dst, VB2_BUF_STATE_DONE);
			vw_quadros++;
			if (vw_dbg)
				pr_info(VW_NOME ": quadro %lu pts_us64 %llu -> %lld us\n", vw_quadros, vf->pts_us64, div_s64((s64)dst->vb2_buf.timestamp, 1000));
		} else {
			v4l2_m2m_buf_done(dst, VB2_BUF_STATE_ERROR);
		}
		vf_put(vf, VW_NOME);
		if (c->drenando && c->rodando)
			mod_delayed_work(c->wq, &c->dreno, msecs_to_jiffies(VW_DRENO_MS));
	}
}

static int vw_recv_cb(int type, void *data, void *priv)
{
	struct vw_ctx *c = priv;

	if (type == VFRAME_EVENT_PROVIDER_VFRAME_READY && c->rodando)
		queue_work(c->wq, &c->copia);
	return 0;
}

static const struct vframe_receiver_op_s vw_recv_ops = { .event_cb = vw_recv_cb };

/* fim do dreno: sem quadro novo por VW_DRENO_MS depois do EOS */
static void vw_dreno_fn(struct work_struct *w)
{
	struct vw_ctx *c = container_of(to_delayed_work(w), struct vw_ctx, dreno);

	if (!c->drenando || !c->rodando)
		return;
	if (vf_peek(VW_NOME)) {
		queue_work(c->wq, &c->copia);
		mod_delayed_work(c->wq, &c->dreno, msecs_to_jiffies(VW_DRENO_MS));
		return;
	}
	vw_cap_last(c);
}

/* ---------- entrada: OUTPUT -> esparser ---------- */
/* junta os buffers ate o primeiro com NAL IDR (tipo 5), inclusive */
static void vw_guarda_idr(struct vw_ctx *c, const u8 *p, u32 n)
{
	u32 i;

	if (!p || c->idr_len + n > VW_IDR_TAM) {
		c->idr_len = 0;
		return;
	}
	memcpy(c->idr_buf + c->idr_len, p, n);
	c->idr_len += n;
	for (i = 0; i + 3 < n; i++)
		if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1 && (p[i + 3] & 0x1f) == 5) {
			c->idr_ok = true;
			return;
		}
}

static void vw_alimenta_fn(struct work_struct *w)
{
	struct vw_ctx *c = container_of(to_delayed_work(w), struct vw_ctx, alimenta);
	struct vb2_v4l2_buffer *src;
	u32 n;

	while (c->rodando && (src = v4l2_m2m_next_src_buf(c->fh.m2m_ctx))) {
		n = vb2_get_plane_payload(&src->vb2_buf, 0);
		/* pouco dado adiantado no anel: ver vw_nivel_max */
		if (n && (stbuf_space(c->vbuf) < n + c->vbuf->canusebuf_size / 2 ||
			  (vw_nivel_max > 0 && c->vbuf->canusebuf_size - stbuf_space(c->vbuf) > vw_nivel_max))) {
			/* buffer cheio: o vh264 libera conforme os quadros saem */
			queue_delayed_work(c->wq, &c->alimenta, msecs_to_jiffies(2));
			return;
		}
		if (n && !c->idr_ok)
			vw_guarda_idr(c, vb2_plane_vaddr(&src->vb2_buf, 0), n);
		/*
		 * Em blocos de 64 KiB (FETCHBUF_SIZE, como o vplay): um I-frame
		 * inteiro num fetch so corrompia cortes de cena. alim_off guarda o
		 * que o parser ja aceitou; o PTS entra uma vez, no inicio.
		 */
		while (n && c->alim_off < n) {
			ssize_t r;
			u32 b;

			if (!c->alim_off)
				es_vpts_checkin_us64(c->vbuf,
					(u64)(div_s64((s64)src->vb2_buf.timestamp, 1000) + VW_PTS_BIAS_US));
			/*
			 * O parser le de um buffer coerente proprio (como o fetchbuf
			 * do vendor no write() do vplay), nao direto do OUTPUT: lido
			 * direto, ~6% dos quadros saiam corrompidos.
			 */
			b = min_t(u32, n - c->alim_off, VW_BNC_TAM);
			memcpy(c->bnc_buf, (u8 *)vb2_plane_vaddr(&src->vb2_buf, 0) + c->alim_off, b);
			r = vw_esparser_write_phys(c->vbuf, c->bnc_phys, b);
			if (r <= 0) {
				queue_delayed_work(c->wq, &c->alimenta, msecs_to_jiffies(5));
				return;
			}
			c->alim_off += r;
		}
		c->alim_off = 0;
		src = v4l2_m2m_src_buf_remove(c->fh.m2m_ctx);
		v4l2_m2m_buf_done(src, VB2_BUF_STATE_DONE);
		if (vw_dbg)
			pr_info(VW_NOME ": in %u bytes ts %lld us\n", n, div_s64((s64)src->vb2_buf.timestamp, 1000));
	}
	if (c->rodando && c->drenando && !c->eos_enviado) {
		/*
		 * O ucode do 3.10 nao esvazia o DPB com NAL de fim: dois IDRs novos
		 * (o inicio do stream, com PTS sentinela) obrigam a saida de tudo
		 * que veio antes; o primeiro sentinela que sair marca o fim.
		 */
		if (c->idr_ok) {
			es_vpts_checkin_us64(c->vbuf, VW_SENT_US);
			vw_esparser_write_phys(c->vbuf, c->idr_phys, c->idr_len);
			es_vpts_checkin_us64(c->vbuf, VW_SENT_US);
			vw_esparser_write_phys(c->vbuf, c->idr_phys, c->idr_len);
		}
		vw_esparser_write_phys(c->vbuf, c->eos_phys, VW_EOS_TAM);
		c->eos_enviado = true;
		pr_info(VW_NOME ": EOS escrito\n");
		mod_delayed_work(c->wq, &c->dreno, msecs_to_jiffies(VW_DRENO_MS));
	}
}

/*
 * Cancela os trabalhos da sessao. A copia pode rearmar o dreno e o dreno pode
 * enfileirar a copia: zera o estado antes e repete ate nada ficar pendente.
 */
static void vw_cancela(struct vw_ctx *c)
{
	c->drenando = false;
	do {
		cancel_work_sync(&c->copia);
		cancel_delayed_work_sync(&c->alimenta);
		cancel_delayed_work_sync(&c->dreno);
	} while (work_pending(&c->copia) || delayed_work_pending(&c->dreno) ||
		 delayed_work_pending(&c->alimenta));
}

/* ---------- sessao do amstream ---------- */
static long vw_as_ioctl(struct vw_ctx *c, unsigned int cmd, unsigned long arg)
{
	return c->as->f_op->unlocked_ioctl(c->as, cmd, arg);
}

/*
 * Canvas do destino do GE2D fora de 0-7 e de 128+: o vh264 programa direto
 * 128+2i para os 21 primeiros buffers e 2(i-21)+2.. (2 a 7) para os buffers
 * 21-23, que existem em 720p (ate 24 na DPB). Com 4/5 do alocador Meson,
 * cada copia reprogramava a referencia do decodificador (Idiocracy: metade
 * dos quadros errados em velocidade maxima).
 */
static int vw_canvas_alto(struct vw_ctx *c, u8 *idx)
{
	u8 baixos[16];
	int n = 0, r;

	for (;;) {
		r = meson_canvas_alloc(c->d->canvas, idx);
		if (r)
			break;
		if (*idx >= 8 && *idx < 128)
			break;
		if (n == ARRAY_SIZE(baixos)) {
			meson_canvas_free(c->d->canvas, *idx);
			r = -EBUSY;
			break;
		}
		baixos[n++] = *idx;
	}
	while (n--)
		meson_canvas_free(c->d->canvas, baixos[n]);
	return r;
}

static int vw_inicia(struct vw_ctx *c)
{
	int r;

	if (c->rodando)
		return 0;
	r = vw_canvas_alto(c, &c->cy);
	if (r)
		return r;
	r = vw_canvas_alto(c, &c->cuv);
	if (r)
		goto e_cy;
	c->ge2d = create_ge2d_work_queue();
	if (!c->ge2d) {
		r = -ENOMEM;
		goto e_cuv;
	}
	vw_vfm_map("rm default");
	r = vw_vfm_map("add default decoder " VW_NOME);
	if (r) {
		pr_err(VW_NOME ": vfm map %d\n", r);
		goto e_map;
	}
	vf_receiver_init(&c->recv, VW_NOME, &vw_recv_ops, c);
	vf_reg_receiver(&c->recv);

	c->as = vw_abre("/dev/amstream_vbuf", O_RDWR);
	if (IS_ERR(c->as)) {
		r = PTR_ERR(c->as);
		pr_err(VW_NOME ": abrir amstream_vbuf %d\n", r);
		goto e_recv;
	}
	memset(&amstream_dec_info, 0, sizeof(amstream_dec_info));
	amstream_dec_info.format = 0;
	amstream_dec_info.width = c->w;
	amstream_dec_info.height = c->h;
	amstream_dec_info.rate = vw_rate;
	amstream_dec_info.param = (void *)0x02;	/* sync_outside */
	r = vw_as_ioctl(c, AMSTREAM_IOC_VFORMAT, VFORMAT_H264);
	if (r)
		pr_err(VW_NOME ": VFORMAT %d\n", r);
	if (!r)
		tsync_set_enable(0);	/* no vplay e ioctl do /dev/amvideo */
	if (!r && (r = vw_as_ioctl(c, AMSTREAM_IOC_PORT_INIT, 0)))
		pr_err(VW_NOME ": PORT_INIT %d\n", r);
	if (r) {
		pr_err(VW_NOME ": amstream ioctl falhou %d\n", r);
		goto e_as;
	}
	c->vbuf = get_buf_by_type(BUF_TYPE_VIDEO);
	c->rodando = true;
	c->drenando = c->eos_enviado = c->fim = false;
	c->idr_len = 0;
	c->idr_ok = false;
	c->alim_off = 0;
	pr_info(VW_NOME ": sessao %ux%u (bpl %u) %.4s, canvas %u/%u\n", c->w, c->h, c->bpl,
		(char *)&c->cap->fourcc, c->cy, c->cuv);
	return 0;
e_as:
	filp_close(c->as, NULL);
e_recv:
	vf_unreg_receiver(&c->recv);
	vw_vfm_map("rm default");
e_map:
	vw_vfm_map("add default decoder amvideo");
	destroy_ge2d_work_queue(c->ge2d);
e_cuv:
	meson_canvas_free(c->d->canvas, c->cuv);
e_cy:
	meson_canvas_free(c->d->canvas, c->cy);
	return r;
}

static void vw_para(struct vw_ctx *c)
{
	struct vframe_s *vf;

	if (!c->rodando)
		return;
	c->rodando = false;
	vw_cancela(c);
	while ((vf = vf_get(VW_NOME)))
		vf_put(vf, VW_NOME);
	filp_close(c->as, NULL);	/* para o vh264 e libera o amstream */
	vf_unreg_receiver(&c->recv);
	vw_vfm_map("rm default");
	vw_vfm_map("add default decoder amvideo");
	destroy_ge2d_work_queue(c->ge2d);
	meson_canvas_free(c->d->canvas, c->cuv);
	meson_canvas_free(c->d->canvas, c->cy);
	pr_info(VW_NOME ": sessao encerrada, %lu quadros, ge2d max %lu us\n",
		vw_quadros, vw_ge2d_us_max);
}

/* ---------- vb2 ---------- */
static int vw_queue_setup(struct vb2_queue *q, unsigned int *nb, unsigned int *np,
			  unsigned int sizes[], struct device *alloc[])
{
	struct vw_ctx *c = vb2_get_drv_priv(q);
	unsigned int t = V4L2_TYPE_IS_OUTPUT(q->type) ? VW_OUT_TAM : c->bpl * c->h * 3 / 2;

	if (*np)
		return sizes[0] < t ? -EINVAL : 0;
	*np = 1;
	sizes[0] = t;
	return 0;
}

static void vw_buf_queue(struct vb2_buffer *vb)
{
	struct vw_ctx *c = vb2_get_drv_priv(vb->vb2_queue);

	v4l2_m2m_buf_queue(c->fh.m2m_ctx, to_vb2_v4l2_buffer(vb));
	if (V4L2_TYPE_IS_OUTPUT(vb->vb2_queue->type)) {
		if (c->rodando)
			mod_delayed_work(c->wq, &c->alimenta, 0);
	} else if (c->rodando || c->fim) {
		queue_work(c->wq, &c->copia);
	}
}

static int vw_start(struct vb2_queue *q, unsigned int count)
{
	struct vw_ctx *c = vb2_get_drv_priv(q);
	int r = 0;

	if (V4L2_TYPE_IS_OUTPUT(q->type)) {
		r = vw_inicia(c);
		if (!r)
			mod_delayed_work(c->wq, &c->alimenta, 0);
	} else {
		c->cap_on = true;
		if (c->rodando)
			queue_work(c->wq, &c->copia);
	}
	if (r) {
		struct vb2_v4l2_buffer *b;

		while ((b = V4L2_TYPE_IS_OUTPUT(q->type) ?
			    v4l2_m2m_src_buf_remove(c->fh.m2m_ctx) :
			    v4l2_m2m_dst_buf_remove(c->fh.m2m_ctx)))
			v4l2_m2m_buf_done(b, VB2_BUF_STATE_QUEUED);
	}
	return r;
}

static void vw_stop(struct vb2_queue *q)
{
	struct vw_ctx *c = vb2_get_drv_priv(q);
	struct vb2_v4l2_buffer *b;

	if (V4L2_TYPE_IS_OUTPUT(q->type)) {
		vw_para(c);
		while ((b = v4l2_m2m_src_buf_remove(c->fh.m2m_ctx)))
			v4l2_m2m_buf_done(b, VB2_BUF_STATE_ERROR);
	} else {
		c->cap_on = false;
		cancel_work_sync(&c->copia);
		while ((b = v4l2_m2m_dst_buf_remove(c->fh.m2m_ctx)))
			v4l2_m2m_buf_done(b, VB2_BUF_STATE_ERROR);
		c->fim = false;
	}
}

static const struct vb2_ops vw_qops = {
	.queue_setup = vw_queue_setup,
	.buf_queue = vw_buf_queue,
	.start_streaming = vw_start,
	.stop_streaming = vw_stop,
};

static int vw_queue_init(void *priv, struct vb2_queue *src, struct vb2_queue *dst)
{
	struct vw_ctx *c = priv;
	int r;

	src->type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	src->io_modes = VB2_MMAP | VB2_DMABUF;
	src->drv_priv = c;
	src->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	src->ops = &vw_qops;
	src->mem_ops = &vb2_dma_contig_memops;
	src->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	src->lock = &c->d->lock;
	src->dev = c->d->dev;
	r = vb2_queue_init(src);
	if (r)
		return r;
	dst->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	dst->io_modes = VB2_MMAP | VB2_DMABUF;
	dst->drv_priv = c;
	dst->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	dst->ops = &vw_qops;
	dst->mem_ops = &vb2_dma_contig_memops;
	dst->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	dst->lock = &c->d->lock;
	dst->dev = c->d->dev;
	return vb2_queue_init(dst);
}

/* o m2m so e usado para as filas; o trabalho roda nos workers proprios */
static void vw_device_run(void *priv)
{
	struct vw_ctx *c = priv;

	v4l2_m2m_job_finish(c->d->m2m, c->fh.m2m_ctx);
}

static int vw_job_ready(void *priv) { return 0; }

static const struct v4l2_m2m_ops vw_m2m_ops = {
	.device_run = vw_device_run,
	.job_ready = vw_job_ready,
};

/* ---------- ioctls ---------- */
static void vw_tamanho(struct vw_ctx *c, u32 w, u32 h)
{
	c->w = clamp_t(u32, ALIGN(w, 2), 64, 1920);
	c->h = clamp_t(u32, ALIGN(h, 2), 64, 1088);
	c->bpl = ALIGN(c->w, 32);
}

static int vw_querycap(struct file *f, void *p, struct v4l2_capability *cap)
{
	strscpy(cap->driver, VW_NOME, sizeof(cap->driver));
	strscpy(cap->card, "amports vh264 (vendor) + GE2D", sizeof(cap->card));
	strscpy(cap->bus_info, "platform:" VW_NOME, sizeof(cap->bus_info));
	return 0;
}

static int vw_enum_fmt_out(struct file *f, void *p, struct v4l2_fmtdesc *d)
{
	if (d->index)
		return -EINVAL;
	d->pixelformat = V4L2_PIX_FMT_H264;
	d->flags = V4L2_FMT_FLAG_COMPRESSED;
	return 0;
}

static int vw_enum_fmt_cap(struct file *f, void *p, struct v4l2_fmtdesc *d)
{
	if (d->index >= ARRAY_SIZE(vw_cap_fmts))
		return -EINVAL;
	d->pixelformat = vw_cap_fmts[d->index].fourcc;
	return 0;
}

static void vw_preenche(struct vw_ctx *c, struct v4l2_format *f, bool out)
{
	struct v4l2_pix_format *p = &f->fmt.pix;

	p->width = c->w;
	p->height = c->h;
	p->field = V4L2_FIELD_NONE;
	p->colorspace = V4L2_COLORSPACE_REC709;
	if (out) {
		p->pixelformat = V4L2_PIX_FMT_H264;
		p->bytesperline = 0;
		p->sizeimage = VW_OUT_TAM;
	} else {
		p->pixelformat = c->cap->fourcc;
		p->bytesperline = c->bpl;
		p->sizeimage = c->bpl * c->h * 3 / 2;
	}
}

static int vw_g_fmt_out(struct file *f, void *p, struct v4l2_format *fmt)
{
	vw_preenche(fh2ctx(f), fmt, true);
	return 0;
}

static int vw_g_fmt_cap(struct file *f, void *p, struct v4l2_format *fmt)
{
	vw_preenche(fh2ctx(f), fmt, false);
	return 0;
}

static int vw_try_fmt_out(struct file *f, void *p, struct v4l2_format *fmt)
{
	struct vw_ctx *c = fh2ctx(f), t = *c;

	if (fmt->fmt.pix.pixelformat != V4L2_PIX_FMT_H264)
		fmt->fmt.pix.pixelformat = V4L2_PIX_FMT_H264;
	vw_tamanho(&t, fmt->fmt.pix.width ?: c->w, fmt->fmt.pix.height ?: c->h);
	vw_preenche(&t, fmt, true);
	return 0;
}

static const struct vw_fmt *vw_acha(u32 fourcc)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(vw_cap_fmts); i++)
		if (vw_cap_fmts[i].fourcc == fourcc)
			return &vw_cap_fmts[i];
	return &vw_cap_fmts[0];
}

static int vw_try_fmt_cap(struct file *f, void *p, struct v4l2_format *fmt)
{
	struct vw_ctx *c = fh2ctx(f), t = *c;

	/* o tamanho vem do OUTPUT (stream); o CAPTURE so escolhe o formato */
	t.cap = vw_acha(fmt->fmt.pix.pixelformat);
	vw_preenche(&t, fmt, false);
	return 0;
}

static int vw_s_fmt_out(struct file *f, void *p, struct v4l2_format *fmt)
{
	struct vw_ctx *c = fh2ctx(f);

	if (vb2_is_busy(v4l2_m2m_get_vq(c->fh.m2m_ctx, fmt->type)))
		return -EBUSY;
	vw_try_fmt_out(f, p, fmt);
	vw_tamanho(c, fmt->fmt.pix.width, fmt->fmt.pix.height);
	return 0;
}

static int vw_s_fmt_cap(struct file *f, void *p, struct v4l2_format *fmt)
{
	struct vw_ctx *c = fh2ctx(f);

	if (vb2_is_busy(v4l2_m2m_get_vq(c->fh.m2m_ctx, fmt->type)))
		return -EBUSY;
	c->cap = vw_acha(fmt->fmt.pix.pixelformat);
	vw_preenche(c, fmt, false);
	return 0;
}

static int vw_g_selection(struct file *f, void *p, struct v4l2_selection *s)
{
	struct vw_ctx *c = fh2ctx(f);

	if (s->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	switch (s->target) {
	case V4L2_SEL_TGT_COMPOSE:
	case V4L2_SEL_TGT_COMPOSE_DEFAULT:
	case V4L2_SEL_TGT_COMPOSE_BOUNDS:
	case V4L2_SEL_TGT_CROP:
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP_BOUNDS:
		s->r.left = s->r.top = 0;
		s->r.width = c->w;
		s->r.height = c->h;
		return 0;
	}
	return -EINVAL;
}

static int vw_try_dec_cmd(struct file *f, void *p, struct v4l2_decoder_cmd *cmd)
{
	if (cmd->cmd != V4L2_DEC_CMD_STOP && cmd->cmd != V4L2_DEC_CMD_START)
		return -EINVAL;
	cmd->flags = 0;
	return 0;
}

static int vw_dec_cmd(struct file *f, void *p, struct v4l2_decoder_cmd *cmd)
{
	struct vw_ctx *c = fh2ctx(f);
	int r = vw_try_dec_cmd(f, p, cmd);

	if (r)
		return r;
	if (cmd->cmd == V4L2_DEC_CMD_START) {
		c->drenando = c->eos_enviado = c->fim = false;
		return 0;
	}
	if (!c->rodando) {
		vw_cap_last(c);
		return 0;
	}
	c->drenando = true;
	pr_info(VW_NOME ": STOP (dreno)\n");
	mod_delayed_work(c->wq, &c->alimenta, 0);
	return 0;
}

static int vw_subscribe(struct v4l2_fh *fh, const struct v4l2_event_subscription *s)
{
	switch (s->type) {
	case V4L2_EVENT_EOS:
		return v4l2_event_subscribe(fh, s, 2, NULL);
	case V4L2_EVENT_SOURCE_CHANGE:
		return v4l2_src_change_event_subscribe(fh, s);
	}
	return v4l2_ctrl_subscribe_event(fh, s);
}

static const struct v4l2_ioctl_ops vw_ioctl_ops = {
	.vidioc_querycap = vw_querycap,
	.vidioc_enum_fmt_vid_out = vw_enum_fmt_out,
	.vidioc_enum_fmt_vid_cap = vw_enum_fmt_cap,
	.vidioc_g_fmt_vid_out = vw_g_fmt_out,
	.vidioc_g_fmt_vid_cap = vw_g_fmt_cap,
	.vidioc_try_fmt_vid_out = vw_try_fmt_out,
	.vidioc_try_fmt_vid_cap = vw_try_fmt_cap,
	.vidioc_s_fmt_vid_out = vw_s_fmt_out,
	.vidioc_s_fmt_vid_cap = vw_s_fmt_cap,
	.vidioc_g_selection = vw_g_selection,
	.vidioc_reqbufs = v4l2_m2m_ioctl_reqbufs,
	.vidioc_querybuf = v4l2_m2m_ioctl_querybuf,
	.vidioc_qbuf = v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf = v4l2_m2m_ioctl_dqbuf,
	.vidioc_expbuf = v4l2_m2m_ioctl_expbuf,
	.vidioc_create_bufs = v4l2_m2m_ioctl_create_bufs,
	.vidioc_prepare_buf = v4l2_m2m_ioctl_prepare_buf,
	.vidioc_streamon = v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff = v4l2_m2m_ioctl_streamoff,
	.vidioc_try_decoder_cmd = vw_try_dec_cmd,
	.vidioc_decoder_cmd = vw_dec_cmd,
	.vidioc_subscribe_event = vw_subscribe,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

/* ---------- arquivo ---------- */
static int vw_open(struct file *f)
{
	struct vw_dev *d = video_drvdata(f);
	struct vw_ctx *c;
	int r;

	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	c->d = d;
	c->cap = &vw_cap_fmts[0];
	vw_tamanho(c, 1920, 1080);
	c->wq = alloc_ordered_workqueue(VW_NOME, WQ_MEM_RECLAIM | WQ_HIGHPRI);
	if (!c->wq) {
		r = -ENOMEM;
		goto e_c;
	}
	INIT_DELAYED_WORK(&c->alimenta, vw_alimenta_fn);
	INIT_WORK(&c->copia, vw_copia_fn);
	INIT_DELAYED_WORK(&c->dreno, vw_dreno_fn);
	c->eos_buf = dma_alloc_coherent(d->dev, VW_EOS_TAM, &c->eos_phys, GFP_KERNEL);
	if (!c->eos_buf) {
		r = -ENOMEM;
		goto e_wq;
	}
	memset(c->eos_buf, 0, VW_EOS_TAM);
	c->idr_buf = dma_alloc_coherent(d->dev, VW_IDR_TAM, &c->idr_phys, GFP_KERNEL);
	if (!c->idr_buf) {
		dma_free_coherent(d->dev, VW_IDR_TAM, c->idr_buf, c->idr_phys);
	dma_free_coherent(d->dev, VW_EOS_TAM, c->eos_buf, c->eos_phys);
		r = -ENOMEM;
		goto e_wq;
	}
	c->bnc_buf = dma_alloc_coherent(d->dev, VW_BNC_TAM, &c->bnc_phys, GFP_KERNEL);
	if (!c->bnc_buf) {
		dma_free_coherent(d->dev, VW_IDR_TAM, c->idr_buf, c->idr_phys);
		dma_free_coherent(d->dev, VW_EOS_TAM, c->eos_buf, c->eos_phys);
		r = -ENOMEM;
		goto e_wq;
	}
	/* end of sequence + end of stream: o ucode do vh264 esvazia o DPB */
	memcpy(c->eos_buf, "\x00\x00\x00\x01\x0a\x00\x00\x00\x01\x0b", 10);

	v4l2_fh_init(&c->fh, video_devdata(f));
	v4l2_ctrl_handler_init(&c->ctrls, 1);
	v4l2_ctrl_new_std(&c->ctrls, NULL, V4L2_CID_MIN_BUFFERS_FOR_CAPTURE, 1, 32, 1, clamp(vw_min_cap, 1, 32));
	c->fh.ctrl_handler = &c->ctrls;
	c->fh.m2m_ctx = v4l2_m2m_ctx_init(d->m2m, c, vw_queue_init);
	if (IS_ERR(c->fh.m2m_ctx)) {
		r = PTR_ERR(c->fh.m2m_ctx);
		goto e_fh;
	}
	v4l2_fh_add(&c->fh, f);
	return 0;
e_fh:
	v4l2_ctrl_handler_free(&c->ctrls);
	v4l2_fh_exit(&c->fh);
	dma_free_coherent(d->dev, VW_BNC_TAM, c->bnc_buf, c->bnc_phys);
	dma_free_coherent(d->dev, VW_IDR_TAM, c->idr_buf, c->idr_phys);
	dma_free_coherent(d->dev, VW_EOS_TAM, c->eos_buf, c->eos_phys);
e_wq:
	destroy_workqueue(c->wq);
e_c:
	kfree(c);
	return r;
}

static int vw_release(struct file *f)
{
	struct vw_ctx *c = fh2ctx(f);
	struct vw_dev *d = c->d;

	mutex_lock(&d->lock);
	v4l2_m2m_ctx_release(c->fh.m2m_ctx);	/* stop_streaming -> vw_para */
	mutex_unlock(&d->lock);
	v4l2_fh_del(&c->fh, f);
	v4l2_fh_exit(&c->fh);
	v4l2_ctrl_handler_free(&c->ctrls);
	c->rodando = c->cap_on = c->fim = false;
	vw_cancela(c);
	destroy_workqueue(c->wq);
	dma_free_coherent(d->dev, VW_BNC_TAM, c->bnc_buf, c->bnc_phys);
	dma_free_coherent(d->dev, VW_IDR_TAM, c->idr_buf, c->idr_phys);
	dma_free_coherent(d->dev, VW_EOS_TAM, c->eos_buf, c->eos_phys);
	kfree(c);
	return 0;
}

static const struct v4l2_file_operations vw_fops = {
	.owner = THIS_MODULE,
	.open = vw_open,
	.release = vw_release,
	.poll = v4l2_m2m_fop_poll,
	.unlocked_ioctl = video_ioctl2,
	.mmap = v4l2_m2m_fop_mmap,
};

int vw_v4l2_init(void)
{
	struct device_node *np;
	struct platform_device *pdev;
	struct vw_dev *d;
	int r;

	np = of_find_compatible_node(NULL, NULL, "amlogic,meson8b-canvas");
	pdev = np ? of_find_device_by_node(np) : NULL;
	of_node_put(np);
	if (!pdev || !platform_get_drvdata(pdev))
		return -EPROBE_DEFER;
	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->dev = &pdev->dev;
	d->canvas = platform_get_drvdata(pdev);
	mutex_init(&d->lock);
	r = v4l2_device_register(d->dev, &d->v4l2);
	if (r)
		goto e_d;
	d->m2m = v4l2_m2m_init(&vw_m2m_ops);
	if (IS_ERR(d->m2m)) {
		r = PTR_ERR(d->m2m);
		goto e_v4l2;
	}
	strscpy(d->vdev.name, VW_NOME, sizeof(d->vdev.name));
	d->vdev.fops = &vw_fops;
	d->vdev.ioctl_ops = &vw_ioctl_ops;
	d->vdev.release = video_device_release_empty;
	d->vdev.lock = &d->lock;
	d->vdev.v4l2_dev = &d->v4l2;
	d->vdev.vfl_dir = VFL_DIR_M2M;
	d->vdev.device_caps = V4L2_CAP_VIDEO_M2M | V4L2_CAP_STREAMING;
	video_set_drvdata(&d->vdev, d);
	r = video_register_device(&d->vdev, VFL_TYPE_VIDEO, -1);
	if (r)
		goto e_m2m;
	vw_d = d;
	pr_info(VW_NOME ": /dev/video%d (H.264 -> NV12/NV21)\n", d->vdev.num);
	return 0;
e_m2m:
	v4l2_m2m_release(d->m2m);
e_v4l2:
	v4l2_device_unregister(&d->v4l2);
e_d:
	kfree(d);
	return r;
}

void vw_v4l2_exit(void)
{
	if (!vw_d)
		return;
	video_unregister_device(&vw_d->vdev);
	v4l2_m2m_release(vw_d->m2m);
	v4l2_device_unregister(&vw_d->v4l2);
	kfree(vw_d);
	vw_d = NULL;
}
