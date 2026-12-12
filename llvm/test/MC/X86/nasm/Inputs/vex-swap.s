vaddps %xmm9, %xmm1, %xmm0
vmovaps %xmm8, %xmm0
.intel_syntax noprefix
vaddps xmm0, xmm1, xmm9
vmovaps xmm0, xmm8
