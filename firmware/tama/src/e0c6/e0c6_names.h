/* TamaLIB's public names, prefixed so they cannot clash with the Epson core (src/core has its own cpu_reset, cpu_step ...). */
#ifndef E0C6_NAMES_H
#define E0C6_NAMES_H
#define cpu_add_bp e0c6_cpu_add_bp
#define cpu_free_bp e0c6_cpu_free_bp
#define cpu_set_speed e0c6_cpu_set_speed
#define cpu_set_osc1_percent e0c6_cpu_set_osc1_percent
#define cpu_get_state e0c6_cpu_get_state
#define cpu_get_depth e0c6_cpu_get_depth
#define cpu_set_input_pin e0c6_cpu_set_input_pin
#define cpu_sync_ref_timestamp e0c6_cpu_sync_ref_timestamp
#define cpu_refresh_hw e0c6_cpu_refresh_hw
#define cpu_reset e0c6_cpu_reset
#define cpu_init e0c6_cpu_init
#define cpu_release e0c6_cpu_release
#define cpu_step e0c6_cpu_step
#define hw_init e0c6_hw_init
#define hw_select_device e0c6_hw_select_device
#define hw_release e0c6_hw_release
#define hw_set_lcd_pin e0c6_hw_set_lcd_pin
#define hw_set_button e0c6_hw_set_button
#define hw_set_buzzer_freq e0c6_hw_set_buzzer_freq
#define hw_enable_buzzer e0c6_hw_enable_buzzer
#define g_hal e0c6_hal
#endif
