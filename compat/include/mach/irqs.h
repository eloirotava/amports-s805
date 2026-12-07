/* SPDX-License-Identifier: GPL-2.0 */
/*
 * mach/irqs.h do 3.10: IRQ fixo = SPI + 32 (AM_IRQ). No 7.2 os numeros sao
 * dinamicos; AM_IRQ(spi) vira o virq mapeado no GIC (compat/vw_io.c).
 */
#ifndef AMVDECW_MACH_IRQS_H
#define AMVDECW_MACH_IRQS_H
#include_next <mach/irqs.h>

unsigned int vw_irq(unsigned int spi);
#undef AM_IRQ
#define AM_IRQ(reg)	vw_irq(reg)
#endif
