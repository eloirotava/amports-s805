#!/usr/bin/env python3
"""Gera patches/0001-api-7.2.patch a partir do vendor/ intocado.

So o que a compat nao alcanca: atribuicoes a campos que deixaram de existir.
"""
import difflib, os, sys

RAIZ = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
A = "drivers/amlogic/amports/"
TROCAS = {
    # 4.15: timer sem .data; o callback recebe o proprio timer, que era o data
    A + "amvdec.c": [("    amvdevtimer.data = (ulong) & amvdevtimer;\n", "")],
    A + "vh264.c": [("    recycle_timer.data = (ulong) & recycle_timer;\n", "")],
    # 4.x: struct class sem .suspend/.resume (o PM do amvideo nao e usado)
    A + "video.c": [("        .suspend = amvideo_class_suspend,\n        .resume = amvideo_class_resume,\n", "")],
}

saida = []
for rel, trocas in sorted(TROCAS.items()):
    orig = open(os.path.join(RAIZ, "vendor", rel), encoding="latin-1").read()
    novo = orig
    for a, b in trocas:
        if novo.count(a) != 1:
            sys.exit(f"{rel}: trecho nao unico: {a!r}")
        novo = novo.replace(a, b)
    saida += difflib.unified_diff(orig.splitlines(True), novo.splitlines(True),
                                  "a/" + rel, "b/" + rel)
os.makedirs(os.path.join(RAIZ, "patches"), exist_ok=True)
open(os.path.join(RAIZ, "patches", "0001-api-7.2.patch"), "w", encoding="latin-1").writelines(saida)
print(len(saida), "linhas")
