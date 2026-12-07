
## Resultado (06/12/2026, Armbian 7.2.7-edge-meson, CMA 64 MB)

- `insmod amvdecw.ko mb_vdec=42 mb_stream=8`; `tools/amtest clip.h264 1920 1080 60`
  (ES H.264 puro: `si.param=0x02`, sync_outside; senao o vh264 recicla tudo esperando PTS).
- H.264 High@4.1 1080p60, 300 quadros: **294 entregues, 79,5 fps** (so decodificacao, sem display).
- Quadro segurado (`segura=1`) **identico bit a bit** ao ffmpeg (Y e UV). Saida: NV12 em
  canvas de blocos 32x32, palavras de 64 bits invertidas.
- `rmmod` limpo. Nao recarregar sem rmmod (classe `amstream` duplicada trava a caixa).
- Correcao chave na compat: `kfifo_put` do 3.10 recebia ponteiro; no 7.2 recebe valor.
