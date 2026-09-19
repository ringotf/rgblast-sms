# Rename OBJECT-file .text*/.rodata* into flash-resident sections for
# pico-sdk copy_to_ram builds. memmap_copy_to_ram.ld keeps .flashtext and
# .flashdata* in FLASH; ordinary .text/.rodata are copied to RAM.
#
# -D defines: OBJCOPY, OUT_DIR, OBJECTS_FILE (newline-separated input .o/.obj paths)

if(NOT OBJCOPY)
  message(FATAL_ERROR "rename_to_flashtext.cmake: OBJCOPY not set")
endif()
if(NOT OUT_DIR)
  message(FATAL_ERROR "rename_to_flashtext.cmake: OUT_DIR not set")
endif()
if(NOT OBJECTS_FILE)
  message(FATAL_ERROR "rename_to_flashtext.cmake: OBJECTS_FILE not set")
endif()
if(NOT EXISTS "${OBJECTS_FILE}")
  message(FATAL_ERROR "rename_to_flashtext.cmake: OBJECTS_FILE missing: ${OBJECTS_FILE}")
endif()

file(MAKE_DIRECTORY "${OUT_DIR}")
file(STRINGS "${OBJECTS_FILE}" _objs)

list(LENGTH _objs _n)
if(_n LESS 1)
  message(FATAL_ERROR "rename_to_flashtext.cmake: no objects in ${OBJECTS_FILE}")
endif()

set(_stamp_lines "")
set(_got_pngle FALSE)
set(_got_miniz FALSE)

foreach(_in ${_objs})
  if(_in STREQUAL "")
    continue()
  endif()
  if(NOT EXISTS "${_in}")
    message(FATAL_ERROR "rename_to_flashtext.cmake: missing object ${_in}")
  endif()
  get_filename_component(_base "${_in}" NAME)

  # Normalize pngle.c.obj / pngle.c.o / pngle.obj → pngle.o (same for miniz).
  set(_out_name "${_base}")
  string(REGEX REPLACE "\\.c\\.obj$" ".o" _out_name "${_out_name}")
  string(REGEX REPLACE "\\.c\\.o$" ".o" _out_name "${_out_name}")
  string(REGEX REPLACE "\\.obj$" ".o" _out_name "${_out_name}")
  # CMake/Ninja sometimes uses pngle.c.obj; also match stem.
  if(_out_name MATCHES "^pngle")
    set(_out_name "pngle.o")
    set(_got_pngle TRUE)
  elseif(_out_name MATCHES "^miniz")
    set(_out_name "miniz.o")
    set(_got_miniz TRUE)
  endif()

  set(_out "${OUT_DIR}/${_out_name}")

  set(_renames
    --rename-section .text=.flashtext
    --rename-section .text.startup=.flashtext
    --rename-section .text.unlikely=.flashtext
    --rename-section .text.hot=.flashtext
    --rename-section .rodata=.flashdata.pngle
    --rename-section .rodata.str1.1=.flashdata.pngle
    --rename-section .rodata.str1.4=.flashdata.pngle
    --rename-section .rodata.cst4=.flashdata.pngle
    --rename-section .rodata.cst8=.flashdata.pngle
    --rename-section .rodata.cst16=.flashdata.pngle
  )

  execute_process(
    COMMAND "${OBJCOPY}" ${_renames} "${_in}" "${_out}"
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _outv
    ERROR_VARIABLE _errv
  )
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR
      "objcopy failed (${_rc}) for ${_in} -> ${_out}:\n${_errv}\n${_outv}")
  endif()
  list(APPEND _stamp_lines "${_out}")
  message(STATUS "flashtext: ${_in} -> ${_out}")
endforeach()

if(NOT _got_pngle OR NOT _got_miniz)
  message(FATAL_ERROR
    "rename_to_flashtext.cmake: expected pngle.o and miniz.o, got stamp=${_stamp_lines} from ${OBJECTS_FILE}")
endif()

file(WRITE "${OUT_DIR}/stamp" "${_stamp_lines}\n")
