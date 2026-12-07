// SPDX-License-Identifier: GPL-2.0
/*
 * amvdecw: simbolos de partes do 3.10 que nao vem junto.
 *
 * - vreal.c (decoder RealVideo, nao incluido).
 * - UIO (adec.c, mapeamento do DSP de audio): o kernel da caixa nao tem
 *   CONFIG_UIO; o audio nao e usado.
 * - get_meson_cpu_version (mach-meson8b/cpu.c): le o mesmo registrador; o
 *   cpu.c original le a bootrom por ponteiro direto, por isso nao entra.
 */
#include <linux/module.h>
#include <linux/types.h>
#include <linux/uio_driver.h>
#include <mach/am_regs.h>
#include <plat/cpu.h>

void vreal_set_fatal_flag(int flag)
{
}

int __uio_register_device(struct module *owner, struct device *parent,
			  struct uio_info *info)
{
	return 0;
}

void uio_unregister_device(struct uio_info *info)
{
}

int get_meson_cpu_version(int level)
{
	switch (level) {
	case MESON_CPU_VERSION_LVL_MAJOR:
		return aml_read_reg32(P_ASSIST_HW_REV);
	case MESON_CPU_VERSION_LVL_MINOR:
		return aml_read_reg32(P_METAL_REVISION) == 0x11111111 ? 0xA : 0xB;
	default:
		return 0;
	}
}
EXPORT_SYMBOL(get_meson_cpu_version);

/*
 * ppmgr (pos-processador do 3.10) nao vem junto: o amlvideo so usa essa
 * regiao como memoria do mmap dos buffers V4L2. O AMLCodec do Kodi nao mapeia
 * (so DQBUF/QBUF com freerun_mode=3, indice + PTS), entao regiao vazia.
 */
void get_ppmgr_buf_info(char **start, unsigned int *size)
{
	*start = NULL;
	*size = 0;
}
