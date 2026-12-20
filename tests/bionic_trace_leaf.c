// Kept in a separate DSO so the trace must cross a DT_NEEDED edge.
__attribute__((noinline, disable_tail_calls, visibility("default"))) int
artlet_trace_leaf(int (*trace)(void**, int), void** buffer, int size) {
    return trace(buffer, size);
}
