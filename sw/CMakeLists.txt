# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.3.1)
set(toolchainVersion 14_2_Rel1)
set(picotoolVersion 2.3.1)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================
# Generated Cmake Pico project file

cmake_minimum_required(VERSION 3.13)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

# Initialise pico_sdk from installed location
# (note this can come from environment, CMake cache etc)
#set(PICO_SDK_PATH "C:/Users/jotap/Documents/Circuits/pico-sdk")

set(PICO_BOARD spotpear_rp2350b_mini CACHE STRING "Board type")
set(PICO_BOARD_HEADER_DIRS ${CMAKE_CURRENT_LIST_DIR}/boards)

# Real chip is 16 MiB (JEDEC dens 0x18). Override pico board default 2 MiB so
# linker FLASH LENGTH and flash_range_* limits match (same as pico_gg_cart).
set(PICO_FLASH_SIZE_BYTES "16777216")

# Pull in Raspberry Pi Pico SDK (must be before project)
include(pico_sdk_import.cmake)

if (PICO_SDK_VERSION_STRING VERSION_LESS "1.4.0")
  message(FATAL_ERROR "Raspberry Pi Pico SDK version 1.4.0 (or later) required. Your version is ${PICO_SDK_VERSION_STRING}")
endif()

project(RGBLAST_SMS C CXX ASM)

set(project_name_ntsc RGBLAST_SMS_NTSC)
set(project_name_pal RGBLAST_SMS_PAL )
set(project_name_pal60 RGBLAST_SMS_PAL60 )
set(project_name_md_ntsc RGBLAST_MD_NTSC)
set(project_name_md_pal RGBLAST_MD_PAL)
set(project_name_md_pal60 RGBLAST_MD_PAL60)

# Single source of truth for UF2 binary-info + OSD firmware version (X.Y.Z).
set(RGBLAST_SMS_VERSION "0.1.1")

# Bluepad32 5.0.0-beta0 vendors BTstack 1.8. The SDK copy is 1.6.2.
set(PICO_BTSTACK_PATH ${CMAKE_CURRENT_LIST_DIR}/third_party/bluepad32/external/btstack CACHE PATH "Bluepad32 BTstack" FORCE)

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()

set(BLUEPAD32_SRC ${CMAKE_CURRENT_LIST_DIR}/third_party/bluepad32)
add_subdirectory(${BLUEPAD32_SRC}/src/components/bluepad32 ${CMAKE_CURRENT_BINARY_DIR}/bluepad32)
target_include_directories(bluepad32 PUBLIC ${CMAKE_CURRENT_LIST_DIR}/md_bt)
target_compile_definitions(bluepad32 PUBLIC ENABLE_BLE=1 ENABLE_CLASSIC=1)


#set(PICO_STACK_SIZE 12288)
#set(PICO_CORE1_STACK_SIZE 16384)
#add_compile_definitions(PICO_USE_STACK_GUARDS=1)



# Add executable. Default name is the project name, version 0.1

# Flash: 16 MiB chip. Firmware/legacy config in low 1 MiB; FatFS @ 0x600000
# (~10 MiB MSC). See flash_fat.c layout comment. FLASH_CONFIG_OFFSET @ 0xFF000.
set(COMMON_SOURCES 
    main.c
    osd_menu.c
    dvi_sms.c
    boot_logo.c
    petscii_font.c
    usb_descriptors.c
    usb_mode.c
    flash_fat.c
    diskio.c
    msc_disk.c
    third_party/fatfs/ff.c
    third_party/fatfs/ffunicode.c
)

# Cold-path TUs stay in flash (XIP): app is copy_to_ram for DVI timing, but
# boot PNG decode + OSD screenshot encoder must not eat SRAM .text/.rodata.
# Built as OBJECT lib; objcopy renames every .text*/.rodata* → .flashtext /
# .flashdata.pngle (see memmap_copy_to_ram.ld). rename script also drops
# pico_stdlib OBJECT pollution from PRIVATE link.
set(PNGLE_XIP_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/third_party/pngle/pngle.c
    ${CMAKE_CURRENT_LIST_DIR}/third_party/pngle/miniz.c
    ${CMAKE_CURRENT_LIST_DIR}/screenshot.c
)
add_library(pngle_xip OBJECT ${PNGLE_XIP_SOURCES})
target_include_directories(pngle_xip PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/third_party/pngle
    ${CMAKE_CURRENT_LIST_DIR}/third_party/fatfs
    ${CMAKE_CURRENT_LIST_DIR}/libdvi
    ${CMAKE_CURRENT_LIST_DIR}
)
target_compile_definitions(pngle_xip PRIVATE PNGLE_NO_GAMMA_CORRECTION=1)
# Prefer one .text/.rodata per TU; rename script still catches .text.* if SDK
# INTERFACE re-adds -ffunction-sections.
target_compile_options(pngle_xip PRIVATE
    -fno-function-sections
    -fno-data-sections
)
# Pull RP2040 compile flags / defs from the SDK (OBJECT pollution filtered later).
target_link_libraries(pngle_xip PRIVATE pico_stdlib)

if(NOT CMAKE_OBJCOPY)
    set(CMAKE_OBJCOPY arm-none-eabi-objcopy)
endif()

set(PNGLE_XIP_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/pngle_xip_flash)
set(PNGLE_XIP_FLASH_OBJECTS
    ${PNGLE_XIP_OUT_DIR}/pngle.o
    ${PNGLE_XIP_OUT_DIR}/miniz.o
    ${PNGLE_XIP_OUT_DIR}/screenshot.o
)
file(GENERATE
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/pngle_xip_objects.txt
    CONTENT "$<JOIN:$<TARGET_OBJECTS:pngle_xip>,
>
"
)
add_custom_command(
    OUTPUT ${PNGLE_XIP_FLASH_OBJECTS} ${PNGLE_XIP_OUT_DIR}/stamp
    COMMAND ${CMAKE_COMMAND} -E make_directory ${PNGLE_XIP_OUT_DIR}
    COMMAND ${CMAKE_COMMAND}
        "-DOBJCOPY=${CMAKE_OBJCOPY}"
        "-DOUT_DIR=${PNGLE_XIP_OUT_DIR}"
        "-DOBJECTS_FILE=${CMAKE_CURRENT_BINARY_DIR}/pngle_xip_objects.txt"
        "-DSTEMS=pngle|miniz|screenshot"
        -P ${CMAKE_CURRENT_LIST_DIR}/cmake/rename_to_flashtext.cmake
    DEPENDS
        pngle_xip
        $<TARGET_OBJECTS:pngle_xip>
        ${CMAKE_CURRENT_BINARY_DIR}/pngle_xip_objects.txt
        ${CMAKE_CURRENT_LIST_DIR}/cmake/rename_to_flashtext.cmake
        ${PNGLE_XIP_SOURCES}
    COMMAND_EXPAND_LISTS
    VERBATIM
    COMMENT "Renaming pngle/miniz/screenshot sections to .flashtext/.flashdata.pngle"
)
add_custom_target(pngle_xip_flash DEPENDS ${PNGLE_XIP_FLASH_OBJECTS} pngle_xip)
    
set(COMMON_LIBRARIES
        hardware_adc
        hardware_dma
        hardware_pio
        hardware_flash
        hardware_pwm
        pico_time 
        pico_multicore 
        libdvi
        pico_stdlib
        pico_stdio_usb
        tinyusb_device
)

add_executable(${project_name_ntsc} ${COMMON_SOURCES})
add_executable(${project_name_pal} ${COMMON_SOURCES})
add_executable(${project_name_pal60} ${COMMON_SOURCES})
add_executable(${project_name_md_ntsc} ${COMMON_SOURCES})
add_executable(${project_name_md_pal} ${COMMON_SOURCES})
add_executable(${project_name_md_pal60} ${COMMON_SOURCES})

add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/libdvi)

pico_set_program_name(${project_name_ntsc} "RGBlast SMS NTSC")
pico_set_program_name(${project_name_pal} "RGBlast SMS PAL")
pico_set_program_name(${project_name_pal} "RGBlast SMS PAL60")
pico_set_program_name(${project_name_md_ntsc} "RGBlast MD NTSC")
pico_set_program_name(${project_name_md_pal} "RGBlast MD PAL")
pico_set_program_name(${project_name_md_pal60} "RGBlast MD PAL60")
pico_set_program_version(${project_name_ntsc} ${RGBLAST_SMS_VERSION})
pico_set_program_version(${project_name_pal} ${RGBLAST_SMS_VERSION})
pico_set_program_version(${project_name_pal60} ${RGBLAST_SMS_VERSION})
pico_set_program_version(${project_name_md_ntsc} ${RGBLAST_SMS_VERSION})
pico_set_program_version(${project_name_md_pal} ${RGBLAST_SMS_VERSION})
pico_set_program_version(${project_name_md_pal60} ${RGBLAST_SMS_VERSION})

#pico_enable_stdio_uart(${project_name_ntsc} 0)
#pico_enable_stdio_uart(${project_name_pal} 0)
# pico_enable_stdio_usb(${PROJECT_NAME} 1)

pico_generate_pio_header(${project_name_ntsc} ${CMAKE_CURRENT_LIST_DIR}/vsync_detector.pio)
pico_generate_pio_header(${project_name_pal} ${CMAKE_CURRENT_LIST_DIR}/vsync_detector.pio)
pico_generate_pio_header(${project_name_pal60} ${CMAKE_CURRENT_LIST_DIR}/vsync_detector.pio)

pico_generate_pio_header(${project_name_ntsc} ${CMAKE_CURRENT_LIST_DIR}/pio_6bpp_color_read.pio)
pico_generate_pio_header(${project_name_pal} ${CMAKE_CURRENT_LIST_DIR}/pio_6bpp_color_read.pio)
pico_generate_pio_header(${project_name_pal60} ${CMAKE_CURRENT_LIST_DIR}/pio_6bpp_color_read.pio)

pico_generate_pio_header(${project_name_ntsc} ${CMAKE_CURRENT_LIST_DIR}/pio_therm_map.pio)
pico_generate_pio_header(${project_name_pal} ${CMAKE_CURRENT_LIST_DIR}/pio_therm_map.pio)
pico_generate_pio_header(${project_name_pal60} ${CMAKE_CURRENT_LIST_DIR}/pio_therm_map.pio)

# MD targets still compile main.c, which includes the SMS PIO headers.
# Capture itself uses the 8-bit program and vsync_detector_md.pio (CSYNC on GPIO34).
foreach(_t ${project_name_md_ntsc} ${project_name_md_pal} ${project_name_md_pal60})
  target_sources(${_t} PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/md_capture.c
    ${CMAKE_CURRENT_LIST_DIR}/md_bt.c
  )
  target_include_directories(${_t} PRIVATE ${CMAKE_CURRENT_LIST_DIR}/md_bt)
  # Two 4 KiB banks in the spare gap, ending where FatFS starts at 0x600000.
  target_compile_definitions(${_t} PRIVATE
    PICO_FLASH_BANK_STORAGE_OFFSET=0x5FE000
    PICO_FLASH_BANK_TOTAL_SIZE=8192
  )
  target_link_libraries(${_t}
    bluepad32
    pico_cyw43_arch_none
    pico_btstack_ble
    pico_btstack_classic
    pico_btstack_cyw43
  )
  pico_generate_pio_header(${_t} ${CMAKE_CURRENT_LIST_DIR}/vsync_detector.pio)
  pico_generate_pio_header(${_t} ${CMAKE_CURRENT_LIST_DIR}/vsync_detector_md.pio)
  pico_generate_pio_header(${_t} ${CMAKE_CURRENT_LIST_DIR}/pio_6bpp_color_read.pio)
  pico_generate_pio_header(${_t} ${CMAKE_CURRENT_LIST_DIR}/pio_therm_map.pio)
  pico_generate_pio_header(${_t} ${CMAKE_CURRENT_LIST_DIR}/pio_8bit_color_read.pio)
endforeach()


#pico_generate_pio_header(${project_name_pal} ${CMAKE_CURRENT_LIST_DIR}/flash_adc.pio)

# SMS: whole image in SRAM. An XIP scanbuf missed the line deadline (red lines).
pico_set_binary_type(${project_name_ntsc} copy_to_ram)
pico_set_binary_type(${project_name_pal} copy_to_ram)
pico_set_binary_type(${project_name_pal60} copy_to_ram)
# MD: execute from flash. The 24bpp scanout, DMA IRQ, TMDS encode, and audio
# fill are .time_critical (RAM). Bluepad32 plus the 24bpp framebuffer do not
# both fit if the Bluetooth stack is copied into SRAM.
pico_set_binary_type(${project_name_md_ntsc} default)
pico_set_binary_type(${project_name_md_pal} default)
pico_set_binary_type(${project_name_md_pal60} default)

# Add the standard include files to the build
foreach(_t ${project_name_ntsc} ${project_name_pal} ${project_name_pal60} ${project_name_md_ntsc} ${project_name_md_pal} ${project_name_md_pal60})
  target_include_directories(${_t} PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/..
    ${CMAKE_CURRENT_LIST_DIR}/third_party/fatfs
    ${CMAKE_CURRENT_LIST_DIR}/third_party/pngle
  )
endforeach()

# Add any user requested libraries
#target_link_libraries(${project_name_ntsc} ${COMMON_LIBRARIES} )
#target_link_libraries(${project_name_pal} ${COMMON_LIBRARIES} )
#target_link_libraries(${project_name_pal60} ${COMMON_LIBRARIES} )

#pico_add_extra_outputs(${project_name_ntsc})
#pico_add_extra_outputs(${project_name_pal})
#pico_add_extra_outputs(${project_name_pal60})

#pico_enable_stdio_usb(${project_name_ntsc} 1)
#pico_enable_stdio_usb(${project_name_pal} 1)
#pico_enable_stdio_usb(${project_name_pal60} 1)

#pico_enable_stdio_uart(${project_name_ntsc} 0)
#pico_enable_stdio_uart(${project_name_pal} 0)
#pico_enable_stdio_uart(${project_name_pal60} 0)


#target_compile_definitions(${project_name_ntsc} PRIVATE PICO_FLASH_ASSUME_CORE1_SAFE=1)
#target_compile_definitions(${project_name_pal} PRIVATE PICO_FLASH_ASSUME_CORE1_SAFE=1)
#target_compile_definitions(${project_name_pal60} PRIVATE PICO_FLASH_ASSUME_CORE1_SAFE=1)

target_compile_definitions(${project_name_ntsc} PRIVATE VIDEO_MODE_NTSC=1)
target_compile_definitions(${project_name_pal} PRIVATE VIDEO_MODE_PAL=1)
target_compile_definitions(${project_name_pal60} PRIVATE VIDEO_MODE_PAL60=1)
target_compile_definitions(${project_name_md_ntsc} PRIVATE VIDEO_MODE_NTSC=1 CONSOLE_MD=1)
target_compile_definitions(${project_name_md_pal} PRIVATE VIDEO_MODE_PAL=1 CONSOLE_MD=1)
target_compile_definitions(${project_name_md_pal60} PRIVATE VIDEO_MODE_PAL60=1 CONSOLE_MD=1)


# Stacks live in SCRATCH_X/Y (not the main-RAM heap used for TMDS malloc).
# Leave PICO_*_STACK_SIZE at SDK defaults (no custom overrides).

#target_link_options(${project_name_ntsc} PRIVATE "-Wl,--section-start=.flashdata=0x10000000" 
#    -ffunction-sections  
#    -fdata-sections 
#    -Wl,--gc-sections 
#    -Wl,--print-memory-usage )


#target_compile_options(${project_name_ntsc} PRIVATE -fstack-usage)
#target_compile_options(${project_name_pal} PRIVATE -fstack-usage)
#target_compile_options(${project_name_pal60} PRIVATE -fstack-usage)

#target_link_options(${project_name_ntsc} PRIVATE "LINKER:--print-memory-usage")
#target_link_options(${project_name_pal} PRIVATE "LINKER:--print-memory-usage")
#target_link_options(${project_name_pal60} PRIVATE "LINKER:--print-memory-usage")



foreach(_t ${project_name_ntsc} ${project_name_pal} ${project_name_pal60} ${project_name_md_ntsc} ${project_name_md_pal} ${project_name_md_pal60})
  add_dependencies(${_t} pngle_xip_flash)
  target_sources(${_t} PRIVATE ${PNGLE_XIP_FLASH_OBJECTS})
  target_link_libraries(${_t} ${COMMON_LIBRARIES} )
  pico_add_extra_outputs(${_t})
  pico_enable_stdio_usb(${_t} 1)
  pico_enable_stdio_uart(${_t} 1)

  # Own tusb_config.h + CDC (+ Reset) descriptors; disable pico_stdio_usb defaults.
  # Background tud_task + without-DTR: Windows serial monitors often skip DTR.
  # Reset vendor IF + 1200-baud BOOTSEL: picotool can reboot a running app
  # (pico_usb_reset; descriptor ITF 2 must match MS OS 2.0).
  target_compile_definitions(${_t} PRIVATE
    # Firmware/OSD version string from RGBLAST_SMS_VERSION (quoted for -D).
    "RGBLAST_SMS_FW_VER=\"${RGBLAST_SMS_VERSION}\""
    # 6 TMDS required: prefill 3 lines x (bright+dim) = 6 bufs before DMA recycle.
    # RAM: dedicated FatFS scratch + reclaim (no blend_lut, collapsed dim LUTs), FF_FS_TINY.
    DVI_N_TMDS_BUFFERS=6
    PNGLE_NO_GAMMA_CORRECTION=1
    PICO_FLASH_ASSUME_CORE1_SAFE=1
    PICO_STDIO_USB_USE_DEFAULT_DESCRIPTORS=0
    PICO_STDIO_USB_ENABLE_IRQ_BACKGROUND_TASK=1
    PICO_STDIO_USB_CONNECTION_WITHOUT_DTR=1
    PICO_STDIO_USB_ENABLE_RESET_VIA_VENDOR_INTERFACE=1
    PICO_STDIO_USB_ENABLE_RESET_VIA_BAUD_RATE=1
    PICO_STDIO_USB_RESET_INTERFACE_SUPPORT_RESET_TO_BOOTSEL=1
    PICO_STDIO_USB_RESET_INTERFACE_SUPPORT_RESET_TO_FLASH_BOOT=1
    PICO_STDIO_USB_RESET_INTERFACE_SUPPORT_MS_OS_20_DESCRIPTOR=1
    # SDK 2.3.1+: required when using custom descriptors + MS OS 2.0.
    PICO_USB_RESET_MS_OS_20_DESCRIPTOR_ITF=2
    # reset_interface.c does not include stdio_usb.h for these defaults:
    PICO_STDIO_USB_RESET_MAGIC_BAUD_RATE=1200
    PICO_STDIO_USB_RESET_BOOTSEL_INTERFACE_DISABLE_MASK=0u
    PICO_STDIO_USB_RESET_RESET_TO_FLASH_DELAY_MS=100
  )
  target_compile_options(${_t} PRIVATE -fstack-usage )
  target_link_options(${_t} PRIVATE "LINKER:--print-memory-usage")
endforeach()