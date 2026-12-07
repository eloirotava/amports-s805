// SPDX-License-Identifier: GPL-2.0
/*
 * amvdecw: atributos de class e kobject no formato do 3.10.
 *
 * compat.h troca class_attrs por class_groups e default_attrs por
 * default_groups so de nome: o que o vendor poe ali continua sendo uma lista
 * de class_attribute / attribute. Aqui isso e convertido antes de chegar ao
 * kernel.
 */
#include <linux/device.h>
#include <linux/kobject.h>
#include <linux/slab.h>
#include <linux/list.h>
#include <linux/mutex.h>

struct vw_cls { struct class *cls; struct class_attribute *at; struct list_head n; };
static LIST_HEAD(vw_clss);
static DEFINE_MUTEX(vw_cls_lock);

int vw_class_register(const struct class *ccls)
{
	struct class *cls = (struct class *)ccls;
	struct class_attribute *at = NULL;
	struct vw_cls *e;
	int ret, i;

	mutex_lock(&vw_cls_lock);
	list_for_each_entry(e, &vw_clss, n)
		if (e->cls == cls)
			at = e->at;
	if (!at && cls->class_groups) {
		/* primeira vez: o "class_groups" do vendor e class_attribute[] */
		e = kzalloc(sizeof(*e), GFP_KERNEL);
		if (e) {
			e->cls = cls;
			e->at = at = (struct class_attribute *)cls->class_groups;
			list_add(&e->n, &vw_clss);
		}
	}
	cls->class_groups = NULL;
	mutex_unlock(&vw_cls_lock);

	ret = class_register(cls);
	if (ret || !at)
		return ret;
	for (i = 0; at[i].attr.name; i++)
		if (class_create_file(cls, &at[i]))
			pr_warn("amvdecw: %s/%s\n", cls->name, at[i].attr.name);
	return 0;
}

void vw_class_free(void)
{
	struct vw_cls *e, *t;

	list_for_each_entry_safe(e, t, &vw_clss, n) {
		/* o 3.10 nao desregistra algumas (ex.: amstream_class no remove) */
		if (class_is_registered(e->cls))
			class_unregister(e->cls);
		list_del(&e->n);
		kfree(e);
	}
}

/* kobj_type com "default_groups" que na verdade e attribute*[] */
struct vw_kt { const struct kobj_type *orig; struct kobj_type kt;
	       struct attribute_group grp; const struct attribute_group *grps[2];
	       struct list_head n; };
static LIST_HEAD(vw_kts);

static const struct kobj_type *vw_kt_conv(const struct kobj_type *t)
{
	struct vw_kt *e;

	if (!t->default_groups)
		return t;
	mutex_lock(&vw_cls_lock);
	list_for_each_entry(e, &vw_kts, n)
		if (e->orig == t)
			goto achou;
	e = kzalloc(sizeof(*e), GFP_KERNEL);
	if (!e) {
		mutex_unlock(&vw_cls_lock);
		return NULL;
	}
	e->orig = t;
	e->kt = *t;
	e->grp.attrs = (struct attribute **)t->default_groups;
	e->grps[0] = &e->grp;
	e->kt.default_groups = e->grps;
	list_add(&e->n, &vw_kts);
achou:
	mutex_unlock(&vw_cls_lock);
	return &e->kt;
}

int vw_kobject_init_and_add(struct kobject *k, const struct kobj_type *t,
			    struct kobject *parent, const char *fmt, ...)
{
	char nome[32];
	va_list ap;

	t = vw_kt_conv(t);
	if (!t)
		return -ENOMEM;
	va_start(ap, fmt);
	vsnprintf(nome, sizeof(nome), fmt, ap);
	va_end(ap);
	return kobject_init_and_add(k, t, parent, "%s", nome);
}

void vw_kt_free(void)
{
	struct vw_kt *e, *t;

	list_for_each_entry_safe(e, t, &vw_kts, n) {
		list_del(&e->n);
		kfree(e);
	}
}
