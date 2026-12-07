// SPDX-License-Identifier: GPL-2.0
/*
 * amvdecw: registradores, IRQs e timers do 3.10 no 7.2.
 *
 * Registradores: o mach/io.h do vendor (intocado) usa a janela virtual fixa
 * do 3.10 (IO_REGS_BASE = 0xFE000000). Cada sub-janela e mapeada aqui com
 * ioremap, e vw_raw_readl/writel traduzem os enderecos dessa janela.
 */
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/slab.h>
#include <linux/timer.h>
#include <linux/string.h>

#define VW_FAKE_BASE	0xFE000000UL
#define VW_FAKE_SIZE	0x00800000UL

/* sub-janelas do mach/io.h do 3.10 (Meson8b) e seus enderecos fisicos */
static const struct { unsigned long virt, size; phys_addr_t phys; } vw_win[] = {
	{ 0xFE008000, 0x008000, 0xC8000000 },	/* IO_MMC_BUS_BASE (DMC, canvas) */
	{ 0xFE0D0000, 0x008000, 0xDA000000 },	/* IO_SECBUS_BASE */
	{ 0xFE100000, 0x100000, 0xC1100000 },	/* IO_CBUS_BASE */
	{ 0xFE200000, 0x100000, 0xC1300000 },	/* IO_AXI_BUS_BASE */
	{ 0xFE400000, 0x200000, 0xD0000000 },	/* IO_APB_BUS_BASE (DOS, VPU) */
	{ 0xFE600000, 0x100000, 0xC8100000 },	/* IO_AOBUS_BASE */
};
static void __iomem *vw_map[ARRAY_SIZE(vw_win)];

int vw_io_init(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(vw_win); i++) {
		vw_map[i] = ioremap(vw_win[i].phys, vw_win[i].size);
		if (!vw_map[i]) {
			pr_err("amvdecw: ioremap %pa falhou\n", &vw_win[i].phys);
			return -ENOMEM;
		}
	}
	return 0;
}

void vw_io_exit(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(vw_win); i++)
		if (vw_map[i])
			iounmap(vw_map[i]);
}

static void __iomem *vw_traduz(const volatile void __iomem *a)
{
	unsigned long v = (unsigned long)a;
	int i;

	if (v - VW_FAKE_BASE >= VW_FAKE_SIZE)
		return (void __iomem *)a;
	for (i = 0; i < ARRAY_SIZE(vw_win); i++)
		if (v - vw_win[i].virt < vw_win[i].size && vw_map[i])
			return vw_map[i] + (v - vw_win[i].virt);
	pr_err_ratelimited("amvdecw: endereco %08lx fora das janelas\n", v);
	WARN_ON_ONCE(1);
	return NULL;
}

u32 vw_raw_readl(const volatile void __iomem *a)
{
	void __iomem *p = vw_traduz(a);
	return p ? __raw_readl(p) : 0;
}
EXPORT_SYMBOL(vw_raw_readl);

void vw_raw_writel(u32 v, volatile void __iomem *a)
{
	void __iomem *p = vw_traduz(a);

	if (p)
		__raw_writel(v, p);
}
EXPORT_SYMBOL(vw_raw_writel);

/*
 * IRQs: no 3.10 o numero era fixo (AM_IRQ(spi) = spi + 32). Aqui mapeia o
 * SPI no GIC; borda de subida, como nos DTs da Amlogic para o vdec/parser.
 */
unsigned int vw_irq(unsigned int spi)
{
	struct device_node *gic = of_find_compatible_node(NULL, NULL, "arm,cortex-a9-gic");
	struct irq_fwspec fs = {
		.param_count = 3,
		.param = { 0 /* SPI */, spi, IRQ_TYPE_EDGE_RISING },
	};
	unsigned int virq;

	if (!gic)
		return 0;
	fs.fwnode = of_fwnode_handle(gic);
	virq = irq_create_fwspec_mapping(&fs);
	of_node_put(gic);
	return virq;
}

/*
 * setup_timer(t, fn, data) do 3.10: o 7.2 chama fn(struct timer_list *).
 * Guarda fn/data por timer e chama pelo trampolim.
 */
struct vw_tm { struct timer_list *t; void (*fn)(unsigned long); unsigned long data; };
static struct vw_tm vw_tms[16];
static DEFINE_SPINLOCK(vw_tm_lock);

static void vw_tm_tramp(struct timer_list *t)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(vw_tms); i++)
		if (vw_tms[i].t == t) {
			vw_tms[i].fn(vw_tms[i].data);
			return;
		}
}

void vw_setup_timer(struct timer_list *t, void (*fn)(unsigned long), unsigned long data)
{
	unsigned long f;
	int i, livre = -1;

	spin_lock_irqsave(&vw_tm_lock, f);
	for (i = 0; i < ARRAY_SIZE(vw_tms); i++) {
		if (vw_tms[i].t == t) {
			livre = i;
			break;
		}
		if (!vw_tms[i].t && livre < 0)
			livre = i;
	}
	if (livre >= 0)
		vw_tms[livre] = (struct vw_tm){ t, fn, data };
	spin_unlock_irqrestore(&vw_tm_lock, f);
	WARN_ON(livre < 0);
	timer_setup(t, vw_tm_tramp, 0);
}

/*
 * Timers do vendor no rmmod: no 3.10 os drivers eram embutidos e varios
 * exits nao cancelam timers que se rearmam (ex.: tsync_state_switch_timer).
 * Todo timer iniciado pelo vendor (init_timer/setup_timer) fica registrado e
 * o modulo os desliga (timer_shutdown_sync impede o rearme) antes dos exits.
 */
static struct timer_list *vw_todos[48];
static int vw_ntodos;

void vw_init_timer(struct timer_list *t)
{
	unsigned long f;
	int i;

	timer_setup(t, NULL, 0);
	spin_lock_irqsave(&vw_tm_lock, f);
	for (i = 0; i < vw_ntodos; i++)
		if (vw_todos[i] == t)
			break;
	if (i == vw_ntodos && vw_ntodos < ARRAY_SIZE(vw_todos))
		vw_todos[vw_ntodos++] = t;
	spin_unlock_irqrestore(&vw_tm_lock, f);
}

void vw_timers_shutdown(void)
{
	int i;

	for (i = 0; i < vw_ntodos; i++)
		timer_shutdown_sync(vw_todos[i]);
	for (i = 0; i < ARRAY_SIZE(vw_tms); i++)
		if (vw_tms[i].t)
			timer_shutdown_sync(vw_tms[i].t);
	vw_ntodos = 0;
	memset(vw_tms, 0, sizeof(vw_tms));
}
