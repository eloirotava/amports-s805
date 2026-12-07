# amvdecw: amports (drivers/amlogic/amports do 3.10 do LibreELEC, intocado)
# + canvas + vfm + tsync/ptsserv, num modulo so, para Meson8b (S805).
A := drivers/amlogic/amports
obj-m := amvdecw.o
amvdecw-y := \
	$(A)/amstream.o $(A)/streambuf.o $(A)/vdec.o $(A)/adec.o $(A)/tsdemux.o \
	$(A)/psparser.o $(A)/esparser.o $(A)/rmparser.o $(A)/amvdec.o \
	$(A)/amstream_profile.o $(A)/tsync_pcr.o \
	$(A)/tsync.o $(A)/timestamp.o $(A)/ptsserv.o \
	$(A)/vh264.o $(A)/m8b/vdec_clk.o $(A)/m8/ucode/h264/vh264_mc.o \
	drivers/amlogic/canvas/canvas.o \
	drivers/amlogic/vfm/vfm.o drivers/amlogic/vfm/vframe_provider.o \
	drivers/amlogic/vfm/vframe_receiver.o \
	compat/vw_main.o compat/vw_io.o compat/vw_class.o compat/vw_mem.o compat/vw_stubs.o compat/vw_vout.o compat/vw_ge2d_teste.o compat/vw_v4l2.o compat/dtbo.o \
	arch/arm/mach-meson8b/power_gate.o \
	$(A)/video.o $(A)/vpp.o arch/arm/mach-meson8b/vpu.o

# MPEG-1/2, MPEG-4 (DivX/Xvid/H.263) e VC-1/WMV3 do 3.10 (intocados), com o
# microcodigo do Meson8 (m8/ucode), para o AMLCodec do Kodi
amvdecw-y += $(A)/vmpeg12.o $(A)/m8/ucode/mpeg12/vmpeg12_mc.o \
	$(A)/vmpeg4.o $(A)/m8/ucode/mpeg4/vmpeg4_mc.o \
	$(A)/vvc1.o $(A)/m8/ucode/vc1/vc1_mc.o
# parametros com o mesmo nome do vh264 num .ko so: prefixo do decoder
CFLAGS_$(A)/vmpeg12.o += -DVW_SUBINIT=vw_vmpeg12 -Dstat=vmpeg12_stat -Ddec_control=vmpeg12_dec_control
CFLAGS_$(A)/vmpeg4.o += -DVW_SUBINIT=vw_vmpeg4 -Dstat=vmpeg4_stat
CFLAGS_$(A)/vvc1.o += -DVW_SUBINIT=vw_vvc1 -Dstat=vvc1_stat

# amlvideo do 3.10 (intocado): /dev/video10, receptor vfm entre o decoder e o
# amvideo; o AMLCodec do Kodi pega/devolve cada quadro por DQBUF/QBUF. Usa o
# videobuf v1 (+ videobuf-res da Amlogic), removido do mainline: vai junto.
amvdecw-y += drivers/amlogic/video_dev/amlvideo.o \
	drivers/media/v4l2-core/videobuf-core.o drivers/media/v4l2-core/videobuf-res.o
CFLAGS_drivers/amlogic/video_dev/amlvideo.o += -DVW_SUBINIT=vw_amlvideo \
	-I$(src)/drivers/amlogic/video_dev -DVFL_TYPE_GRABBER=VFL_TYPE_VIDEO -Dtimeval=__kernel_v4l2_timeval -Dstrlcpy=strscpy
CFLAGS_drivers/media/v4l2-core/videobuf-core.o += -Dtimeval=__kernel_v4l2_timeval -Dmmap_sem=mmap_lock -Ddebug=videobuf_debug
CFLAGS_drivers/media/v4l2-core/videobuf-res.o += -Dtimeval=__kernel_v4l2_timeval -Ddebug=videobuf_res_debug

# GE2D do 3.10 (intocado): copia canvas 32x32 do vh264 -> canvas linear
G := drivers/amlogic/display/ge2d
amvdecw-y += $(G)/bitblt.o $(G)/fillrect.o $(G)/ge2d_hw.o $(G)/ge2dgen.o \
	$(G)/ge2d_wq.o $(G)/stretchblt.o $(G)/ge2d_main.o $(G)/blend.o
CFLAGS_$(G)/ge2d_main.o += -DVW_SUBINIT=vw_ge2d

ccflags-y := -I$(src)/compat/include -I$(src)/arch/arm/mach-meson8b/include \
	-I$(src)/arch/arm/plat-meson/include -I$(src)/include -I$(src)/$(A)
ccflags-y += -include $(src)/compat/compat.h
ccflags-y += -DCONFIG_ARCH_MESON8B -DCONFIG_AM_VDEC_H264 -DCONFIG_AM_VIDEO
ccflags-y += -DCONFIG_AM_VDEC_MPEG12 -DCONFIG_AM_VDEC_MPEG4 -DCONFIG_AM_VDEC_VC1
ccflags-y += -DCONFIG_MESON_LEGACY_REGISTER_API=1 -DCONFIG_AM_PTSSERVER -DCONFIG_AM_TIMESYNC \
	-DCONFIG_AM_STREAMING -DCONFIG_AML_VFM -DCONFIG_AM_CANVAS -DCONFIG_AM_GE2D
CFLAGS_$(A)/vh264.o += -DVW_VH264
ccflags-y += -Wno-error=incompatible-pointer-types -Wno-error=implicit-function-declaration
ccflags-y += -DCONFIG_V4L_AMLOGIC_VIDEO
# como no LibreELEC: o vh264 avisa PROVIDER_START (o amlvideo so entra no
# modo do Kodi, omx_secret_mode, com esse evento) e reseta por evento RESET
ccflags-y += -DCONFIG_POST_PROCESS_MANAGER

# varios module_init num .ko so (compat.h, VW_SUBINIT)
CFLAGS_drivers/amlogic/canvas/canvas.o += -DVW_SUBINIT=vw_canvas
CFLAGS_drivers/amlogic/vfm/vfm.o += -DVW_SUBINIT=vw_vfm
CFLAGS_$(A)/amstream.o += -DVW_SUBINIT=vw_amstream
CFLAGS_$(A)/vdec.o += -DVW_SUBINIT=vw_vdec
CFLAGS_$(A)/amvdec.o += -DVW_SUBINIT=vw_amvdec
CFLAGS_$(A)/tsync_pcr.o += -DVW_SUBINIT=vw_tsync_pcr
CFLAGS_$(A)/vh264.o += -DVW_SUBINIT=vw_vh264
CFLAGS_$(A)/tsync.o += -DVW_SUBINIT=vw_tsync
CFLAGS_$(A)/video.o += -DVW_SUBINIT=vw_video -DVW_VIDEO
# vpu.c: so a memoria do VD1; init (postcore) nao e chamado, clock fica no CCF
CFLAGS_arch/arm/mach-meson8b/vpu.o += -DVW_SUBINIT=vw_vpu -Dpostcore_initcall=module_init \
	-Drequest_vpu_clk_vmod=vw_vendor_request_vpu_clk_vmod -Drelease_vpu_clk_vmod=vw_vendor_release_vpu_clk_vmod
# power_gate.c: so switch_mod_gate_*; o init (power_gate_init) nao e chamado
CFLAGS_arch/arm/mach-meson8b/power_gate.o += -DVW_SUBINIT=vw_pgate
# a propria compat usa a API real
CFLAGS_compat/vw_main.o += -DVW_COMPAT_IMPL
CFLAGS_compat/vw_io.o += -DVW_COMPAT_IMPL
CFLAGS_compat/vw_class.o += -DVW_COMPAT_IMPL
CFLAGS_compat/vw_vout.o += -DVW_COMPAT_IMPL
CFLAGS_compat/vw_mem.o += -DVW_COMPAT_IMPL
asflags-y += -Wa,-I$(obj)/compat
CFLAGS_compat/vw_ge2d_teste.o += -DVW_COMPAT_IMPL
CFLAGS_compat/vw_v4l2.o += -DVW_COMPAT_IMPL
