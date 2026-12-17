# Generate gnustep-base's config.h and GSConfig.h without running configure.
#
# config.h.in is an autoheader template: every `#undef NAME` follows a
# comment that says what configure checks for it.  The common kinds
# (header, function, library, type, struct member, declaration) are checked
# here the same way configure checks them; everything else is set below,
# following the matching test in configure.ac.  Values that configure can
# only find by running a program are set from what those programs report on
# the supported targets.

include(CheckIncludeFile)
include(CheckFunctionExists)
include(CheckLibraryExists)
include(CheckSymbolExists)
include(CheckTypeSize)
include(CheckStructHasMember)
include(CheckCSourceCompiles)

# Headers of optional dependencies that this build does not use.  configure
# only looks for them when the matching feature is enabled.
set(GS_CFG_SKIP_HEADER_REGEX
  "^(gmp|zlib|zstd|icu|dns_sd|bfd|ffi|callback|dbghelp|procfs|tzfile)\\.h$|^(curl|libxml|libxslt|unicode|dispatch|avahi-[a-z]+|gnutls|objc|gnu-libiconv)/")
# Functions of optional dependencies, and functions set below instead.
set(GS_CFG_SKIP_FUNCTION_REGEX
  "^(gnutls_|xml|dispatch_|_dispatch_|ffi_|objc_|_Block_copy$|Sleep$|register_printf_function$|gethostbyname_r$|strerror_r$|__builtin_)")

# AC_INCLUDES_DEFAULT
set(GS_CFG_DEFAULT_INCLUDES "")
foreach(h stdio.h stdlib.h string.h inttypes.h stdint.h strings.h sys/types.h
          sys/stat.h unistd.h)
  string(MAKE_C_IDENTIFIER "GS_CFG_INC_${h}" v)
  check_include_file("${h}" ${v})
  if(${v})
    list(APPEND GS_CFG_DEFAULT_INCLUDES "${h}")
  endif()
endforeach()

function(gs_cfg_set name)
  set("GS_CFG_${name}" "${ARGN}" PARENT_SCOPE)
endfunction()

function(gs_cfg_compiles var source)
  set(CMAKE_REQUIRED_QUIET ON)
  check_c_source_compiles("${source}" ${var})
  set(${var} "${${var}}" PARENT_SCOPE)
endfunction()

# Find the value of a constant integer expression by compiling, like
# AC_COMPUTE_INT does when cross compiling.
function(gs_cfg_compute_int out expr includes)
  set(src "")
  foreach(h IN LISTS includes)
    string(APPEND src "#include <${h}>\n")
  endforeach()
  string(APPEND src "${GS_CFG_EXTRA_SOURCE}")
  foreach(v 1 2 4 8 16 24 32 40 48 56 64 80 96 128)
    string(MAKE_C_IDENTIFIER "GS_CFG_INT_${expr}_${v}" var)
    set(CMAKE_REQUIRED_QUIET ON)
    check_c_source_compiles(
      "${src}\ntypedef char gs_check[(${expr}) == ${v} ? 1 : -1];\nint main(void) { return 0; }"
      ${var})
    if(${var})
      set(${out} ${v} PARENT_SCOPE)
      return()
    endif()
  endforeach()
  set(${out} 0 PARENT_SCOPE)
endfunction()

# Read the names and their comments from config.h.in.
function(gs_cfg_read_template file)
  file(READ "${file}" text)
  string(REPLACE ";" "," text "${text}")
  string(REPLACE "\n" ";" lines "${text}")
  set(comment "")
  set(in_comment FALSE)
  set(names "")
  foreach(line IN LISTS lines)
    if(line MATCHES "^/\\*")
      set(comment "")
      set(in_comment TRUE)
    endif()
    if(in_comment)
      string(APPEND comment " ${line}")
      if(line MATCHES "\\*/")
        set(in_comment FALSE)
      endif()
      continue()
    endif()
    if(line MATCHES "^#undef ([A-Za-z0-9_]+)$")
      set(name "${CMAKE_MATCH_1}")
      list(APPEND names "${name}")
      string(REGEX REPLACE "[ \t]+" " " comment "${comment}")
      set("GS_CFG_COMMENT_${name}" "${comment}" PARENT_SCOPE)
      set(comment "")
    endif()
  endforeach()
  set(GS_CFG_NAMES "${names}" PARENT_SCOPE)
endfunction()

# Run the generic checks for every name whose comment names one.
macro(gs_cfg_generic_checks)
  foreach(_n IN LISTS GS_CFG_NAMES)
    set(_c "${GS_CFG_COMMENT_${_n}}")
    if(_c MATCHES "have the <([^>]+)> header file")
      set(_h "${CMAKE_MATCH_1}")
      if(NOT _h MATCHES "${GS_CFG_SKIP_HEADER_REGEX}")
        check_include_file("${_h}" "GS_CHK_${_n}")
        if(GS_CHK_${_n})
          set(GS_CFG_${_n} 1)
        endif()
      endif()
    elseif(_c MATCHES "have the ['`]([A-Za-z0-9_]+)' function")
      set(_f "${CMAKE_MATCH_1}")
      if(NOT _f MATCHES "${GS_CFG_SKIP_FUNCTION_REGEX}")
        check_function_exists("${_f}" "GS_CHK_${_n}")
        if(GS_CHK_${_n})
          set(GS_CFG_${_n} 1)
        endif()
      endif()
    elseif(_c MATCHES "has the type '([^']+)'")
      set(CMAKE_EXTRA_INCLUDE_FILES ${GS_CFG_DEFAULT_INCLUDES})
      check_type_size("${CMAKE_MATCH_1}" "GS_CHK_${_n}")
      unset(CMAKE_EXTRA_INCLUDE_FILES)
      if(NOT GS_CHK_${_n} STREQUAL "")
        set(GS_CFG_${_n} 1)
      endif()
    elseif(_c MATCHES "'([A-Za-z0-9_]+)' is a member of '(struct [A-Za-z0-9_]+)'")
      set(_m "${CMAKE_MATCH_1}")
      set(_s "${CMAKE_MATCH_2}")
      check_struct_has_member("${_s}" "${_m}"
        "${GS_CFG_DEFAULT_INCLUDES}" "GS_CHK_${_n}" LANGUAGE C)
      if(GS_CHK_${_n})
        set(GS_CFG_${_n} 1)
      endif()
    endif()
  endforeach()
endmacro()

# Write config.h: `#undef NAME` becomes `#define NAME value` for every name
# with a GS_CFG_<NAME> value and `/* #undef NAME */` otherwise.
function(gs_cfg_write_config_h in out)
  file(READ "${in}" text)
  foreach(n IN LISTS GS_CFG_NAMES)
    if(DEFINED "GS_CFG_${n}")
      set(v "${GS_CFG_${n}}")
      if(v MATCHES "^\\(")
        set(line "#define ${n}${v}")
      else()
        set(line "#define ${n} ${v}")
      endif()
    else()
      set(line "/* #undef ${n} */")
    endif()
    string(REGEX REPLACE "\n#undef ${n}\n" "\n${line}\n" text "${text}")
  endforeach()
  # AC_USE_SYSTEM_EXTENSIONS block: autoconf defines these unconditionally,
  # except the Minix-only and the conditional _XOPEN_SOURCE ones.
  string(REGEX MATCHALL "\n# undef [A-Za-z0-9_]+\n" ext "${text}")
  foreach(e IN LISTS ext)
    string(REGEX REPLACE "^\n# undef ([A-Za-z0-9_]+)\n$" "\\1" n "${e}")
    if(n MATCHES "^(_MINIX|_POSIX_SOURCE|_POSIX_1_SOURCE|_XOPEN_SOURCE)$")
      set(line "/* # undef ${n} */")
    else()
      set(line "# define ${n} 1")
    endif()
    string(REPLACE "\n# undef ${n}\n" "\n${line}\n" text "${text}")
  endforeach()
  # Every supported target is little endian.
  string(REPLACE "\n#  undef WORDS_BIGENDIAN\n" "\n/* #  undef WORDS_BIGENDIAN */\n"
    text "${text}")
  gs_write_if_changed("${out}" "${text}")
endfunction()

function(gs_write_if_changed file text)
  set(old "")
  if(EXISTS "${file}")
    file(READ "${file}" old)
  endif()
  if(NOT old STREQUAL text)
    file(WRITE "${file}" "${text}")
  endif()
endfunction()
