# Third-party components and licenses

The firmware built from this repository combines the following components. All of them
are under permissive licenses; no non-commercial code and no code under copyleft terms that
apply to the firmware is compiled in. The only GPL code linked is the GCC runtime (`libgcc`,
`libstdc++`), which is covered by the GCC Runtime Library Exception.

| Component | Location | License | License text |
|---|---|---|---|
| Neko Project 21/W (rev108β7), based on Neko Project II | `components/np2/np21w/` | BSD 3-Clause, © 1999-2025 NP2 developer team | `components/np2/np21w/LICENSES/LICENSE.TXT` |
| IA-32 CPU core of Neko Project 21/W (`i386c/`, used by the 386 engine) | `components/np2/np21w/i386c/` | BSD 2-Clause, © 2002-2004, 2012 NONAKA Kimihiro, © 2018-2025 SimK, © 2024 Gocaine Project | `components/np2/np21w/LICENSES/LICENSE-I386C.TXT`, `LICENSE-I386C-FPU.TXT`, `LICENSE-I386C-SIMD.TXT` (overview: `LICENSE-IA32.TXT`) |
| Berkeley SoftFloat Release 3e (x87 FPU of the 386 engine) | `components/np2/np21w/i386c/ia32/instructions/fpu/softfloat3/` | BSD 3-Clause, © 2011-2018 The Regents of the University of California | `components/np2/np21w/i386c/ia32/instructions/fpu/softfloat3/COPYING.txt` |
| QEMU Cirrus CLGD 54xx declarations (one header, `wab/cirrus_vga_extern.h`, needed by the PCI code of the 386 engine) | `components/np2/np21w/wab/cirrus_vga_extern.h` | MIT, © 2004 Fabrice Bellard, © 2004 Makoto Suzuki | the header of the file |
| ymfm FM synthesis (np21w `sound/mamebsd`, `sound/mamebsdsub`) | `components/np2/np21w/sound/mamebsd*` | BSD 3-Clause, © 2021 Aaron Giles | `components/np2/np21w/LICENSES/mamebsd/LICENSE-MAME-BSD.TXT` |
| LIO GCIRCLE outline computation (part of `lio/gcircle.c`) | `components/np2/np21w/lio/gcircle.c` | MIT, © 2026 msonrm | `components/np2/np21w/LICENSES/LICENSE-LIO.TXT` |
| zlib 1.2.2 (inflate only) | `components/np2/np21w/zlib/` | zlib license, © 1995-2004 Jean-loup Gailly and Mark Adler | `components/np2/np21w/LICENSES/LICENSE-ZLIB.TXT` |
| ESP-IDF v6.0.2 | installed toolchain (`~/.espressif`) | Apache License 2.0, © Espressif Systems | https://github.com/espressif/esp-idf/blob/master/LICENSE; the third-party parts of ESP-IDF are listed in its `docs/en/COPYRIGHT.rst` |
| FreeRTOS kernel (part of ESP-IDF) | ESP-IDF `components/freertos` | MIT, © Amazon.com, Inc. | the headers of the FreeRTOS sources in ESP-IDF |
| picolibc C library (part of ESP-IDF) | ESP-IDF `components/esp_libc` | BSD and similar permissive licenses of its many authors | ESP-IDF `components/esp_libc/COPYING.picolibc` |
| FatFs (part of ESP-IDF) | ESP-IDF `components/fatfs` | FatFs license (BSD-style), © ChaN | the headers of the FatFs sources in ESP-IDF |
| Mbed TLS / TF-PSA-Crypto (part of ESP-IDF, linked by ESP-IDF components) | ESP-IDF `components/mbedtls` | Apache License 2.0 | the `LICENSE` file of the component in ESP-IDF |
| GCC runtime libraries (`libgcc`, `libstdc++`) | toolchain `riscv32-esp-elf` | GPL 3 with the GCC Runtime Library Exception 3.1 | https://www.gnu.org/licenses/gcc-exception-3.1.html |
| badge-bsp 2.1.0 (Tanmatsu board support) | `managed_components/badgeteam__badge-bsp` | MIT, © Badge.Team / Nicolai Electronics | `managed_components/badgeteam__badge-bsp/LICENSE` |
| Tanmatsu drivers (coprocessor, TCA8418, ES8156, MIPI-DSI panel abstraction, SSD1619, MPR121) pulled in by badge-bsp | `managed_components/nicolaielectronics__*` | MIT, © Nicolai Electronics | the `LICENSE` file / manifest of each component |
| BMI270 sensor driver (Bosch Sensortec API) pulled in by badge-bsp | `managed_components/nicolaielectronics__bmi270` | BSD 3-Clause, © 2023 Bosch Sensortec GmbH, © 2025 Nicolai Electronics | `managed_components/nicolaielectronics__bmi270/LICENSE` |
| Espressif LCD/touch/LED components pulled in by badge-bsp | `managed_components/espressif__*` | Apache License 2.0, © Espressif Systems | the `LICENSE` file in each component |
| pax-gfx 2.2.2 (GUI graphics) | `managed_components/robotman2412__pax-gfx` | MIT, © Julian Scheffers | `managed_components/robotman2412__pax-gfx/LICENSE` |
| Saira Regular / Saira Condensed fonts (bitmap conversions in pax-gfx, used by the menu) | `managed_components/robotman2412__pax-gfx/core/src/fonts/font_bitmap_saira*.c` | SIL Open Font License 1.1, © 2016 The Saira Project Authors | `LICENSES/OFL-1.1-Saira.txt` |
| VHD disk image support (`fdd/hdd_vhd.h`, part of Neko Project 21/W) | `components/np2/np21w/fdd/hdd_vhd.h` | 2-clause BSD as xnp2 (lpproj, SimK), per the file header | the file header |

Parts of the Neko Project 21/W distribution that are under other licenses were **left out** of this
port on purpose: the GPL'd MAME sound cores (`sound/mame`), the non-commercial fmgen
(`sound/fmgen`), the GPL'd DOSBox-derived x87 FPU emulators of the i386c core
(`fpemul_dosbox.c`, `fpemul_dosbox2.c`; the 386 engine uses SoftFloat 3e instead), the older
SoftFloat 2 FPU, the window accelerator drivers (`wab/`, except the one MIT header above), the
network drivers (`network/`) and the Windows-only extensions (c86ctl, SCCI).

Fonts generated with `tools/mkfont.py` are derived from the public-domain fonts in `tools/fonts/`
(sources and license texts in `tools/fonts/README.md`) and carry those fonts' licenses. The fonts
are not compiled into the firmware.

The original Tanmatsu template app this project started from was released under CC0-1.0;
none of its terms are needed for this project.
