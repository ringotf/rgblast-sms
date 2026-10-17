# Rename OBJECT-file .text*/.rodata* into flash-resident sections for
# pico-sdk copy_to_ram builds. memmap_copy_to_ram.ld keeps .flashtext and
# .flashdata* in FLASH; ordinary .text/.rodata are copied to RAM.
#
# -D defines: OBJCOPY, OUT_DIR, OBJECTS_FILE (newline-separated input .o/.obj paths)
# Optional: OBJDUMP (derived from OBJCOPY if omitted), STEMS (pipe-separated
# basename stems to keep, default pngle|miniz|screenshot)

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

if(NOT OBJDUMP)
  # arm-none-eabi-objcopy -> arm-none-eabi-objdump (same dir)
  get_filename_component(_objcopy_dir "${OBJCOPY}" DIRECTORY)
  get_filename_component(_objcopy_name "${OBJCOPY}" NAME)
  string(REPLACE "objcopy" "objdump" _objdump_name "${_objcopy_name}")
  set(OBJDUMP "${_objcopy_dir}/${_objdump_name}")
endif()
if(NOT EXISTS "${OBJDUMP}")
  message(FATAL_ERROR "rename_to_flashtext.cmake: OBJDUMP missing: ${OBJDUMP}")
endif()

if(NOT STEMS)
  set(STEMS "pngle|miniz|screenshot")
endif()

file(MAKE_DIRECTORY "${OUT_DIR}")
file(STRINGS "${OBJECTS_FILE}" _objs)

list(LENGTH _objs _n)
if(_n LESS 1)
  message(FATAL_ERROR "rename_to_flashtext.cmake: no objects in ${OBJECTS_FILE}")
endif()

set(_stamp_lines "")
set(_kept "")

foreach(_in ${_objs})
  if(_in STREQUAL "")
    continue()
  endif()
  if(NOT EXISTS "${_in}")
    message(FATAL_ERROR "rename_to_flashtext.cmake: missing object ${_in}")
  endif()
  get_filename_component(_base "${_in}" NAME)

  # Normalize foo.c.obj / foo.c.o / foo.obj -> foo.o
  set(_out_name "${_base}")
  string(REGEX REPLACE "\\.c\\.obj$" ".o" _out_name "${_out_name}")
  string(REGEX REPLACE "\\.c\\.o$" ".o" _out_name "${_out_name}")
  string(REGEX REPLACE "\\.obj$" ".o" _out_name "${_out_name}")

  # Only keep cold TUs (ignore pico_stdlib OBJECT pollution from PRIVATE link).
  string(REGEX MATCH "^(${STEMS})" _stem_hit "${_out_name}")
  if(NOT _stem_hit)
    continue()
  endif()
  # Canonical short names
  if(_out_name MATCHES "^pngle")
    set(_out_name "pngle.o")
  elseif(_out_name MATCHES "^miniz")
    set(_out_name "miniz.o")
  elseif(_out_name MATCHES "^screenshot")
    set(_out_name "screenshot.o")
  endif()

  set(_out "${OUT_DIR}/${_out_name}")

  # Discover every .text* / .rodata* section (function/data-sections or not).
  execute_process(
    COMMAND "${OBJDUMP}" -h "${_in}"
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _hdrs
    ERROR_VARIABLE _errv
  )
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "objdump -h failed (${_rc}) for ${_in}:\n${_errv}")
  endif()

  set(_renames "")
  set(_seen_text FALSE)
  set(_seen_rodata FALSE)
  string(REGEX MATCHALL "\n[ \t]*[0-9]+[ \t]+(\\.[^ \t]+)" _sec_matches "\n${_hdrs}")
  foreach(_m ${_sec_matches})
    string(REGEX REPLACE "\n[ \t]*[0-9]+[ \t]+" "" _sec "${_m}")
    if(_sec MATCHES "^\\.text")
      list(APPEND _renames --rename-section "${_sec}=.flashtext")
      set(_seen_text TRUE)
    elseif(_sec MATCHES "^\\.rodata")
      list(APPEND _renames --rename-section "${_sec}=.flashdata.pngle")
      set(_seen_rodata TRUE)
    endif()
  endforeach()

  if(NOT _renames)
    message(WARNING "flashtext: no .text/.rodata sections in ${_in} (copy as-is)")
    execute_process(
      COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_in}" "${_out}"
      RESULT_VARIABLE _rc
    )
  else()
    execute_process(
      COMMAND "${OBJCOPY}" ${_renames} "${_in}" "${_out}"
      RESULT_VARIABLE _rc
      OUTPUT_VARIABLE _outv
      ERROR_VARIABLE _errv
    )
  endif()
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR
      "objcopy failed (${_rc}) for ${_in} -> ${_out}:\n${_errv}\n${_outv}")
  endif()
  list(APPEND _stamp_lines "${_out}")
  list(APPEND _kept "${_out_name}")
  list(LENGTH _renames _nr)
  message(STATUS "flashtext: ${_in} -> ${_out} (${_nr} renames, text=${_seen_text} rodata=${_seen_rodata})")
endforeach()

# Avoid IN_LIST (CMP0057) -- script mode may not enable the NEW policy.
foreach(_need pngle.o miniz.o)
  list(FIND _kept "${_need}" _idx)
  if(_idx LESS 0)
    message(FATAL_ERROR
      "rename_to_flashtext.cmake: expected ${_need} among ${_kept} from ${OBJECTS_FILE}")
  endif()
endforeach()

file(WRITE "${OUT_DIR}/stamp" "${_stamp_lines}\n")
