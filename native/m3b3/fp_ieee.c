/* fp_ieee.c - ps5_fp_ieee() for SDKs that lack it (upstream ps5-payload-sdk). PS5_Vulkan's newer app_crt.cpp calls it
 * from _start; the module never runs _start (module_start is its entry), so this only has to link and be correct.
 * Weak: an SDK libc that has its own wins. Clears MXCSR flush-to-zero (bit 15) and denormals-are-zero (bit 6). */
__attribute__((weak)) void ps5_fp_ieee(void) {
    unsigned int mxcsr;
    __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
    mxcsr &= ~0x8040u;
    __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr));
}
