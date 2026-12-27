idf_component_register(
	SRCS
		"main.c"
		"gui.c"
		"gui_ui.c"
		"gui_browser.c"
		"gui_settings.c"
		"console.c"
		"prof.c"
	PRIV_REQUIRES
		esp_driver_gptimer
		riscv
		esp_lcd
		esp_timer
		esp_driver_usb_serial_jtag
		esp_driver_gpio
		esp_app_format
		vfs
		fatfs
		nvs_flash
		badge-bsp
		pax-gfx
		np2
	INCLUDE_DIRS
		"."
)

idf_build_set_property(COMPILE_OPTIONS "-Wno-error=unused-variable" APPEND)
idf_build_set_property(COMPILE_OPTIONS "-Wno-error=unused-const-variable" APPEND)
