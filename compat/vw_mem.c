// SPDX-License-Identifier: GPL-2.0
/*
 * amvdecw: memoria do 3.10 no 7.2.
 *
 * 1) Blocos reservados: no 3.10 o boot separava memoria fisica para cada no
 *    com "reserve-memory" (find_reserve_block / get_reserve_block_addr). Aqui
 *    o bloco vem do CMA (dma_alloc_coherent no dispositivo do no) na primeira
 *    vez que o vendor pede.
 * 2) ioremap de RAM: o 3.10 deixava ioremap_nocache/ioremap_wc em paginas de
 *    RAM (fetchbuf, buffers do decoder); o 7.2 recusa. Dentro de um bloco
 *    reservado devolve o mapeamento coerente; outra RAM ganha um vmap sem
 *    cache; o resto e ioremap normal.
 * 3) dma_alloc_coherent(NULL, ...): o dispositivo vira o do no "vdec".
 */
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/dma-mapping.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>
#include <linux/io.h>
#include <linux/slab.h>
#include <linux/module.h>

struct vw_blk {
	char nome[32];
	struct device *dev;
	void *virt;
	dma_addr_t phys;
	size_t size;
};
static struct vw_blk vw_blks[4];

/* MB por no (0 = o "reserve-memory" do DT, como no LibreELEC) */
static unsigned int mb_vdec, mb_stream;
module_param(mb_vdec, uint, 0444);
module_param(mb_stream, uint, 0444);
MODULE_PARM_DESC(mb_vdec, "vdec block size in MB (0 = DT, 64)");
MODULE_PARM_DESC(mb_stream, "mesonstream block size in MB (0 = DT, 32)");
static int vw_nblks;
static DEFINE_MUTEX(vw_mem_lock);

static struct device *vw_dev_do_no(const char *nome)
{
	struct device_node *np = of_find_node_by_name(NULL, nome);
	struct platform_device *pd;

	if (!np)
		return NULL;
	pd = of_find_device_by_node(np);
	of_node_put(np);
	return pd ? &pd->dev : NULL;
}

int find_reserve_block_by_name(const char *nome)
{
	struct device_node *np;
	struct vw_blk *b;
	u32 tam;
	int i, ret = -1;

	mutex_lock(&vw_mem_lock);
	for (i = 0; i < vw_nblks; i++)
		if (!strcmp(vw_blks[i].nome, nome)) {
			ret = i;
			goto fim;
		}
	if (vw_nblks >= ARRAY_SIZE(vw_blks))
		goto fim;
	np = of_find_node_by_name(NULL, nome);
	if (!np)
		goto fim;
	if (of_property_read_u32(np, "reserve-memory", &tam)) {
		of_node_put(np);
		goto fim;
	}
	of_node_put(np);
	if (!strcmp(nome, "vdec") && mb_vdec)
		tam = mb_vdec << 20;
	if (!strcmp(nome, "mesonstream") && mb_stream)
		tam = mb_stream << 20;
	b = &vw_blks[vw_nblks];
	b->dev = vw_dev_do_no(nome);
	if (!b->dev)
		goto fim;
	b->virt = dma_alloc_coherent(b->dev, tam, &b->phys, GFP_KERNEL);
	if (!b->virt) {
		pr_err("amvdecw: CMA lacks %u MB for %s (increase cma=)\n", tam >> 20, nome);
		put_device(b->dev);
		goto fim;
	}
	strscpy(b->nome, nome, sizeof(b->nome));
	b->size = tam;
	pr_info("amvdecw: block %s %pad +%zu MB\n", nome, &b->phys, b->size >> 20);
	ret = vw_nblks++;
fim:
	mutex_unlock(&vw_mem_lock);
	return ret;
}
EXPORT_SYMBOL(find_reserve_block_by_name);

int find_reserve_block(const char *nome, int idx)
{
	return find_reserve_block_by_name(nome);
}
EXPORT_SYMBOL(find_reserve_block);

phys_addr_t get_reserve_block_addr(int i)
{
	return (i >= 0 && i < vw_nblks) ? vw_blks[i].phys : 0;
}
EXPORT_SYMBOL(get_reserve_block_addr);

phys_addr_t get_reserve_block_size(int i)
{
	return (i >= 0 && i < vw_nblks) ? vw_blks[i].size : 0;
}
EXPORT_SYMBOL(get_reserve_block_size);

static struct device *vw_dev_vdec;

void vw_mem_free(void)
{
	int i;

	for (i = 0; i < vw_nblks; i++) {
		dma_free_coherent(vw_blks[i].dev, vw_blks[i].size, vw_blks[i].virt,
				  vw_blks[i].phys);
		put_device(vw_blks[i].dev);
	}
	vw_nblks = 0;
	if (vw_dev_vdec) {
		put_device(vw_dev_vdec);
		vw_dev_vdec = NULL;
	}
}

struct device *vw_dev(void)
{
	if (!vw_dev_vdec)
		vw_dev_vdec = vw_dev_do_no("vdec");	/* ref devolvida em vw_mem_free */
	return vw_dev_vdec;
}
EXPORT_SYMBOL(vw_dev);

/* ioremap de enderecos fisicos que podem ser RAM */
struct vw_vm { void *va; struct list_head n; };
static LIST_HEAD(vw_vms);

void __iomem *vw_ioremap(phys_addr_t pa, size_t size, bool wc)
{
	unsigned long pfn = PHYS_PFN(pa);
	unsigned int n, i;
	struct page **pg;
	struct vw_vm *e;
	void *va;

	for (i = 0; i < vw_nblks; i++)
		if (pa >= vw_blks[i].phys && pa + size <= vw_blks[i].phys + vw_blks[i].size)
			return (void __iomem *)(vw_blks[i].virt + (pa - vw_blks[i].phys));
	if (!pfn_valid(pfn))
		return wc ? ioremap_wc(pa, size) : ioremap(pa, size);

	n = DIV_ROUND_UP(offset_in_page(pa) + size, PAGE_SIZE);
	pg = kmalloc_array(n, sizeof(*pg), GFP_KERNEL);
	e = kzalloc(sizeof(*e), GFP_KERNEL);
	if (!pg || !e)
		goto falha;
	for (i = 0; i < n; i++)
		pg[i] = pfn_to_page(pfn + i);
	va = vmap(pg, n, VM_MAP, wc ? pgprot_writecombine(PAGE_KERNEL)
				    : pgprot_noncached(PAGE_KERNEL));
	kfree(pg);
	if (!va)
		goto falha;
	e->va = va;
	mutex_lock(&vw_mem_lock);
	list_add(&e->n, &vw_vms);
	mutex_unlock(&vw_mem_lock);
	return (void __iomem *)(va + offset_in_page(pa));
falha:
	kfree(pg);
	kfree(e);
	return NULL;
}
EXPORT_SYMBOL(vw_ioremap);

void vw_iounmap(volatile void __iomem *a)
{
	void *va = (void *)((unsigned long)a & PAGE_MASK);
	struct vw_vm *e;
	int i;

	for (i = 0; i < vw_nblks; i++)
		if ((void *)a >= vw_blks[i].virt && (void *)a < vw_blks[i].virt + vw_blks[i].size)
			return;
	mutex_lock(&vw_mem_lock);
	list_for_each_entry(e, &vw_vms, n)
		if (e->va == va) {
			list_del(&e->n);
			mutex_unlock(&vw_mem_lock);
			vunmap(va);
			kfree(e);
			return;
		}
	mutex_unlock(&vw_mem_lock);
	iounmap(a);
}
EXPORT_SYMBOL(vw_iounmap);
