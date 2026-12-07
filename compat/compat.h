/* SPDX-License-Identifier: GPL-2.0 */
/*
 * amvdecw: incluido a forca em todo .c do vendor/ (amports, canvas, vfm do
 * kernel 3.10 do LibreELEC), para compilar sem editar o codigo da Amlogic.
 * Os headers de plataforma do 3.10 vem do proprio vendor (arch/arm/...);
 * compat/include so sobrepoe o que depende de mapeamento fixo (io, irqs).
 */
#ifndef AMVDECW_COMPAT_H
#define AMVDECW_COMPAT_H
/* os .c da propria compat (VW_COMPAT_IMPL) usam a API real do 7.2 */
#ifndef VW_COMPAT_IMPL
#include <linux/stat.h>
/* 4.x: parametro/atributo com bit de execucao e recusado (amlog: S_IRWXU) */
#undef S_IRWXU
#define S_IRWXU (S_IRUSR | S_IWUSR)

#include <linux/version.h>
#include <linux/types.h>
#include <linux/device.h>
#include <linux/sysfs.h>
#include <linux/init.h>
#include <linux/module.h>

/* amlog.h: descricoes dos parametros de log (vinham do Kconfig) */
#define LOG_DEFAULT_LEVEL_DESC	"log level"
#define LOG_DEFAULT_MASK_DESC	"log mask"

/* 6.4: class_create perdeu o argumento owner. */
#define class_create(owner, name)	(class_create)(name)

/* 4.x: CLASS_ATTR(nome, modo, show, store) saiu. */
#define CLASS_ATTR(_name, _mode, _show, _store) \
	struct class_attribute class_attr_##_name = __ATTR(_name, _mode, _show, _store)

/* struct class sem class_attrs (compat/vw_class.c; patches/ troca o campo) */
void vw_class_attrs_set(const struct class *cls, struct class_attribute *at);
int vw_class_register(const struct class *cls);
#define class_register(c)	vw_class_register(c)

/*
 * Memoria reservada do 3.10 (aml_reserved_start + reserve-memory por no):
 * aqui vem do CMA na hora do probe (compat/vw_mem.c).
 */
int find_reserve_block(const char *name, int idx);
int find_reserve_block_by_name(const char *name);
phys_addr_t get_reserve_block_addr(int blk);
phys_addr_t get_reserve_block_size(int blk);

/*
 * Varios module_init num .ko so: nesses arquivos (VW_SUBINIT no Kbuild)
 * module_init/exit viram funcoes nomeadas, chamadas por compat/vw_main.c na
 * ordem de link do 3.10.
 */
#ifdef VW_SUBINIT
#undef module_init
#undef module_exit
#define VW_CAT_(a, b)		a##b
#define VW_CAT(a, b)		VW_CAT_(a, b)
#define module_init(fn)		int VW_CAT(VW_SUBINIT, _init)(void); \
				int VW_CAT(VW_SUBINIT, _init)(void) { return fn(); }
#define module_exit(fn)		void VW_CAT(VW_SUBINIT, _exit)(void); \
				void VW_CAT(VW_SUBINIT, _exit)(void) { fn(); }
#undef arch_initcall
#undef subsys_initcall
#undef fs_initcall
#define arch_initcall(fn)	module_init(fn)
#define subsys_initcall(fn)	module_init(fn)
#define fs_initcall(fn)		module_init(fn)
#endif

/*
 * Registradores: mach/io.h do 3.10 (intocado) usa enderecos virtuais fixos
 * (IO_REGS_BASE 0xFE000000, mapeados no boot por meson_map_default_io), ate
 * em inicializadores estaticos. Aqui esses enderecos so existem como valores:
 * __raw_readl/__raw_writel (base de readl, aml_read_reg32, READ_VREG...)
 * traduzem a janela 0xFE000000-0xFE7FFFFF para as regioes mapeadas com
 * ioremap (compat/vw_io.c). Qualquer outro endereco passa direto.
 */
#include <linux/io.h>
u32 vw_raw_readl(const volatile void __iomem *a);
void vw_raw_writel(u32 v, volatile void __iomem *a);
#undef __raw_readl
#undef __raw_writel
#define __raw_readl(a)		vw_raw_readl(a)
#define __raw_writel(v, a)	vw_raw_writel(v, a)
#include <mach/io.h>
#include <mach/irqs.h>

/* 5.6: ioremap_nocache saiu (ioremap ja e sem cache) */
#include <linux/dma-mapping.h>
void __iomem *vw_ioremap(phys_addr_t pa, size_t size, bool wc);
void vw_iounmap(volatile void __iomem *a);
#define ioremap_nocache(a, s)	vw_ioremap(a, s, false)
#undef ioremap_wc
#define ioremap_wc(a, s)	vw_ioremap(a, s, true)
#undef iounmap
#define iounmap(a)		vw_iounmap(a)
/* 3.10 aceitava dma_alloc_coherent(NULL, ...): vira o dispositivo do vdec */
struct device *vw_dev(void);
#define dma_alloc_coherent(d, s, h, f) \
	dma_alloc_coherent((d) ? (d) : vw_dev(), s, h, f)
#define dma_free_coherent(d, s, c, h) \
	dma_free_coherent((d) ? (d) : vw_dev(), s, c, h)
#undef dma_map_single
#undef dma_unmap_single
#define dma_map_single(d, p, s, r) \
	dma_map_single_attrs((d) ? (d) : vw_dev(), p, s, r, 0)
#define dma_unmap_single(d, a, s, r) \
	dma_unmap_single_attrs((d) ? (d) : vw_dev(), a, s, r, 0)
#define dma_sync_single_for_device(d, a, s, r) \
	dma_sync_single_for_device((d) ? (d) : vw_dev(), a, s, r)
#define dma_sync_single_for_cpu(d, a, s, r) \
	dma_sync_single_for_cpu((d) ? (d) : vw_dev(), a, s, r)

/*
 * 4.15: timers sem .data; o callback recebe a struct timer_list. Onde o
 * vendor usa init_timer + .function, o argumento era o proprio timer (vale
 * igual). setup_timer(t, fn, data) guarda o data (compat/vw_io.c).
 */
#include <linux/timer.h>
void vw_init_timer(struct timer_list *t);
#define init_timer(t)		vw_init_timer(t)
void vw_setup_timer(struct timer_list *t, void (*fn)(unsigned long), unsigned long data);
#define setup_timer(t, fn, d)	vw_setup_timer(t, fn, d)
#define del_timer_sync(t)	timer_delete_sync(t)
#define del_timer(t)		timer_delete(t)

/*
 * 4.13: struct class trocou class_attrs por class_groups. O vendor so
 * conhece class_attrs, entao todo class_groups dele e na verdade uma lista de
 * class_attribute: vw_class_register (compat/vw_class.c) cria os arquivos.
 */
#define class_attrs		class_groups

/* 5.18: kobj_type.default_attrs saiu; idem, convertido no init_and_add */
#include <linux/kobject.h>
#define default_attrs		default_groups
int vw_kobject_init_and_add(struct kobject *k, const struct kobj_type *t,
			    struct kobject *parent, const char *fmt, ...);
#define kobject_init_and_add	vw_kobject_init_and_add

/* 3.19: file->f_dentry saiu */
#define f_dentry		f_path.dentry

/* major.h da Amlogic: base fixa acima dos majors estaticos (3.10: 255) */
#define CHRDEV_MAJOR_HASH_SIZE	255

/*
 * vh264.c usa pts_discontinue fora do #ifdef CONFIG_GE2D_KEEP_FRAME que o
 * declara (o LibreELEC sempre compilava com GE2D). Sem GE2D, a variavel vem
 * daqui, so para o vh264.
 */
#if defined(VW_VH264) && !defined(CONFIG_GE2D_KEEP_FRAME)
static bool __maybe_unused pts_discontinue;
#endif

/*
 * 3.13: kfifo_put(fifo, val) passou a receber o VALOR; no 3.10 recebia um
 * ponteiro para ele (kfifo_put(&q, &vf)). Com a API nova o vendor
 * enfileiraria o endereco da variavel local. kfifo_in(fifo, ptr, 1) e a
 * semantica do 3.10.
 */
#include <linux/kfifo.h>
#undef kfifo_put
#define kfifo_put(fifo, ptr)	kfifo_in(fifo, ptr, 1)

#ifdef VW_VIDEO
/* video.c: a IRQ do VIU vsync e do meson-drm; vsync vem de vw_vout.c */
#include <linux/interrupt.h>
int vw_request_irq(unsigned int, irq_handler_t, unsigned long, const char *, void *);
void vw_free_irq(unsigned int, void *);
#define request_irq vw_request_irq
#define free_irq vw_free_irq
/* so existe com CONFIG_VSYNC_RDMA, mas e usada sempre (bug do vendor) */
extern bool to_notify_trick_wait;
/* arch_initcall (video_early_init) e module_init no mesmo arquivo */
#undef arch_initcall
#define arch_initcall(fn)	int vw_video_early(void); \
				int vw_video_early(void) { return fn(); }
#endif


/* removido no 3.15; o GE2D (ge2d_wq.c) espera o fim do comando com ele */
#include <linux/wait.h>
#include <linux/sched.h>
#define interruptible_sleep_on_timeout(wq, t) ({ DEFINE_WAIT(__vw_w); long __vw_r; \
	prepare_to_wait(wq, &__vw_w, TASK_INTERRUPTIBLE); __vw_r = schedule_timeout(t); \
	finish_wait(wq, &__vw_w); __vw_r; })

#endif /* VW_COMPAT_IMPL */
#endif /* AMVDECW_COMPAT_H */
