/* Fuzzing only: original program main is not executed. */
#define main cluster_original_main
#include "cluster_timer_raw-v5.c"
#undef main
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    project_config_t cfg;
    (void)read_config_bytes(data, size, &cfg);
    return 0;
}
