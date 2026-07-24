# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.2.0)
set(toolchainVersion 14_2_Rel1)
set(picotoolVersion 2.2.0-a4)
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

set(PICO_BOARD pico CACHE STRING "Board type")

# Pull in Raspberry Pi Pico SDK (must be before project)
include(pico_sdk_import.cmake)

if (PICO_SDK_VERSION_STRING VERSION_LESS "1.4.0")
  message(FATAL_ERROR "Raspberry Pi Pico SDK version 1.4.0 (or later) required. Your version is ${PICO_SDK_VERSION_STRING}")
endif()

project(RGBLAST_SMS C CXX ASM)

set(project_name_ntsc RGBLAST_SMS_NTSC)
set(project_name_pal RGBLAST_SMS_PAL )
set(project_name_pal60 RGBLAST_SMS_PAL60 )

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()


#set(PICO_STACK_SIZE 12288)
#set(PICO_CORE1_STACK_SIZE 16384)
#add_compile_definitions(PICO_USE_STACK_GUARDS=1)



# Add executable. Default name is the project name, version 0.1

set(COMMON_SOURCES 
    main.c
    boot_logo.c
    usb_descriptors.c
    fb_dump.c
)
    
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

add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/libdvi)

pico_set_program_name(${project_name_ntsc} "RGBlast SMS NTSC")
pico_set_program_name(${project_name_pal} "RGBlast SMS PAL")
pico_set_program_name(${project_name_pal} "RGBlast SMS PAL60")
pico_set_program_version(${project_name_ntsc} "0.1")
pico_set_program_version(${project_name_pal} "0.1")
pico_set_program_version(${project_name_pal60} "0.1")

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


#pico_generate_pio_header(${project_name_pal} ${CMAKE_CURRENT_LIST_DIR}/flash_adc.pio)

# Required for DVI scanbuf timing (XIP was too slow → red timing lines).
pico_set_binary_type(${project_name_ntsc} copy_to_ram)
pico_set_binary_type(${project_name_pal} copy_to_ram)
pico_set_binary_type(${project_name_pal60} copy_to_ram)

# Add the standard include files to the build
foreach(_t ${project_name_ntsc} ${project_name_pal} ${project_name_pal60})
  target_include_directories(${_t} PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/..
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



foreach(_t ${project_name_ntsc} ${project_name_pal} ${project_name_pal60})
  target_link_libraries(${_t} ${COMMON_LIBRARIES} )
  pico_add_extra_outputs(${_t})
  pico_enable_stdio_usb(${_t} 1)
  pico_enable_stdio_uart(${_t} 0)

  # Own tusb_config.h + CDC (+ Reset) descriptors; disable pico_stdio_usb defaults.
  # Background tud_task + without-DTR: Windows serial monitors often skip DTR.
  # Reset vendor IF + 1200-baud BOOTSEL: picotool can reboot a running app
  # (reset_interface.c from pico_stdio_usb; descriptor ITF 2 must match).
  target_compile_definitions(${_t} PRIVATE
    PICO_FLASH_ASSUME_CORE1_SAFE=1
    PICO_STDIO_USB_USE_DEFAULT_DESCRIPTORS=0
    PICO_STDIO_USB_ENABLE_IRQ_BACKGROUND_TASK=1
    PICO_STDIO_USB_CONNECTION_WITHOUT_DTR=1
    PICO_STDIO_USB_ENABLE_RESET_VIA_VENDOR_INTERFACE=1
    PICO_STDIO_USB_ENABLE_RESET_VIA_BAUD_RATE=1
    PICO_STDIO_USB_RESET_INTERFACE_SUPPORT_RESET_TO_BOOTSEL=1
    PICO_STDIO_USB_RESET_INTERFACE_SUPPORT_RESET_TO_FLASH_BOOT=1
    PICO_STDIO_USB_RESET_INTERFACE_SUPPORT_MS_OS_20_DESCRIPTOR=1
    # reset_interface.c does not include stdio_usb.h for these defaults:
    PICO_STDIO_USB_RESET_MAGIC_BAUD_RATE=1200
    PICO_STDIO_USB_RESET_BOOTSEL_INTERFACE_DISABLE_MASK=0u
    PICO_STDIO_USB_RESET_RESET_TO_FLASH_DELAY_MS=100
  )
  target_compile_options(${_t} PRIVATE -fstack-usage )
  target_link_options(${_t} PRIVATE "LINKER:--print-memory-usage")
endforeach()