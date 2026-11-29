/* ehframe.ld - the unwind-table boundary symbols libunwind looks for (it does not use dl_iterate_phdr here).
 * Passed as a second -T after ps5-pie.ld (build-lsfg.sh); same definitions as PS5_Vulkan's
 * tooling/psbc/ps5-pie-unwind.ld. */
PROVIDE(__eh_frame_start = ADDR(.eh_frame));
PROVIDE(__eh_frame_end = ADDR(.eh_frame) + SIZEOF(.eh_frame));
PROVIDE(__eh_frame_hdr_start = ADDR(.eh_frame_hdr));
PROVIDE(__eh_frame_hdr_end = ADDR(.eh_frame_hdr) + SIZEOF(.eh_frame_hdr));
