.section .rodata, "a", %progbits

.macro embed file, symbol
.global _inc_\symbol
.align 16
_inc_\symbol:
    .incbin "\file"
.endm

embed "tl.vert.gxp", tlVertexGxp
embed "tl.color.frag.gxp", tlColorFragmentGxp
embed "tl.texture.frag.gxp", tlTextureFragmentGxp
