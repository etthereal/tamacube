// If a later core has no native-routine log (core_board_after.h then defines no pix_board_nat_log_alloc), this one stands in, so the
// app still links. The core's own definition, when there is one, wins over this weak one.
__attribute__((weak)) int pix_board_nat_log_alloc(void) {
    return 1;
}
