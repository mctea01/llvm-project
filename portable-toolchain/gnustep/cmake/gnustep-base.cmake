# gnustep-base (Foundation) built without configure or gnustep-make.
#
# File lists come from upstream's GNUmakefiles (read by GNUmakefileVars.cmake),
# config.h and GSConfig.h from the checks in gnustep-base-config.cmake, and the
# compile flags from what gnustep-make passes.  Optional dependencies (libxml2,
# GnuTLS, libcurl, libdispatch, zlib, GMP, Avahi) are left out, so the classes
# that need them report themselves unavailable at run time, as with
# configure --disable-<feature>.  ICU is used where the system provides it
# (icu.dll on Windows 10 1903 and later), as configure does.
include(GNUmakefileVars)
include(gnustep-base-config)

set(GSB "${GNUSTEP_BASE_SOURCE_DIR}")
if(NOT EXISTS "${GSB}/Source/NSObject.m")
  message(FATAL_ERROR "gnustep-base sources not found in ${GSB}")
endif()
set(GSB_GEN "${CMAKE_CURRENT_BINARY_DIR}/gnustep-base")
file(MAKE_DIRECTORY "${GSB_GEN}/GNUstepBase")

option(GNUSTEP_ICU "Use ICU (Windows: the system icu.dll; Linux: system libicu)" ${WIN32})

# --- Version ----------------------------------------------------------------
file(STRINGS "${GSB}/Version" _ver REGEX "^[A-Z_]+=")
foreach(l IN LISTS _ver)
  if(l MATCHES "^([A-Z_]+)=(.*)$")
    set("GSB_${CMAKE_MATCH_1}" "${CMAKE_MATCH_2}")
  endif()
endforeach()
set(GSB_VERSION "${GSB_MAJOR_VERSION}.${GSB_MINOR_VERSION}.${GSB_SUBMINOR_VERSION}")
set(GSB_INTERFACE "${GSB_MAJOR_VERSION}.${GSB_MINOR_VERSION}")

# --- Target names as gnustep-make spells them ---------------------------------
string(REGEX MATCH "^[^-]+" GS_TARGET_CPU "${GNUSTEP_TRIPLE}")
if(GS_TARGET_CPU MATCHES "^i[3-6]86$")
  set(GS_TARGET_CPU ix86)
endif()
if(GS_MSVC)
  set(GS_TARGET_OS windows)
elseif(MINGW)
  set(GS_TARGET_OS mingw32)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(GS_TARGET_OS linux-gnu)
else()
  message(FATAL_ERROR "gnustep-base: unsupported target ${GNUSTEP_TRIPLE}")
endif()

# --- File lists from the GNUmakefiles ----------------------------------------
set(GSMK__NAMES "")
gs_make_set(GNUSTEP_TARGET_OS ${GS_TARGET_OS})
gs_make_set(OBJC2RUNTIME 1)
gs_make_set(HAVE_BLOCKS 1)
gs_make_set(OBJCAUTORELEASEPOOL 1)
gs_make_set(GNUSTEP_BASE_HAVE_NEWKVO 1)
gs_make_set(OBJC_RUNTIME_LIB ng)
gs_make_set(WITH_FFI libffi)
gs_make_set(GNUSTEP_BASE_WITH_NSURLSESSION 0)
gs_make_set(GNUSTEP_BASE_HAVE_MDNS 0)
gs_make_set(GNUSTEP_BASE_HAVE_AVAHI 0)
gs_make_set(base yes)
gs_make_set(add no)
gs_make_read("${GSB}/Source/GNUmakefile")
gs_make_words(gsb_objc libgnustep-base_OBJC_FILES)
gs_make_words(gsb_subprojects libgnustep-base_SUBPROJECTS)
gs_make_words(gsb_fnd_headers FOUNDATION_HEADERS)
gs_make_words(gsb_base_headers GNUSTEPBASE_HEADERS)
gs_make_words(gsb_cf_headers COREFOUNDATION_HEADERS)
list(REMOVE_DUPLICATES gsb_subprojects)
list(TRANSFORM gsb_objc PREPEND "${GSB}/Source/")

set(gsb_sub_objc "")
set(gsb_sub_c "")
foreach(sp IN LISTS gsb_subprojects)
  gs_make_read("${GSB}/Source/${sp}/GNUmakefile")
  gs_make_words(o ${sp}_OBJC_FILES)
  gs_make_words(c ${sp}_C_FILES)
  list(TRANSFORM o PREPEND "${GSB}/Source/${sp}/")
  list(TRANSFORM c PREPEND "${GSB}/Source/${sp}/")
  list(APPEND gsb_sub_objc ${o})
  list(APPEND gsb_sub_c ${c})
  set_source_files_properties(${o} ${c} PROPERTIES GSB_SUBPROJECT ${sp})
endforeach()

gs_make_read("${GSB}/Resources/GNUmakefile")
gs_make_words(gsb_res_languages base-resources_LANGUAGES)
gs_make_words(gsb_res_dirs base-resources_RESOURCE_DIRS)
gs_make_words(gsb_res_localized base-resources_LOCALIZED_RESOURCE_FILES)

include(CheckCSourceRuns)

# --- config.h -----------------------------------------------------------------
gs_cfg_read_template("${GSB}/Headers/GNUstepBase/config.h.in")

set(CMAKE_REQUIRED_LIBRARIES "")
# config.h turns on the system extensions (AC_USE_SYSTEM_EXTENSIONS), so the
# checks see the same declarations the sources will.
set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE=1)
if(WIN32)
  # configure finds inet_ntop and friends after adding ws2_32 to LIBS.
  list(APPEND CMAKE_REQUIRED_LIBRARIES ws2_32)
else()
  # configure: AC_CHECK_LIB(m, main), dlopen in dl, AC_CHECK_LIB(rt, sched_yield).
  foreach(lf m:cos dl:dlopen rt:sched_yield)
    string(REPLACE ":" ";" lf "${lf}")
    list(GET lf 0 l)
    list(GET lf 1 f)
    check_library_exists(${l} ${f} "" GS_CHK_LIB_${l})
    if(GS_CHK_LIB_${l})
      list(APPEND CMAKE_REQUIRED_LIBRARIES ${l})
      string(TOUPPER "${l}" L)
      set(GS_CFG_HAVE_LIB${L} 1)
    endif()
  endforeach()
  list(APPEND CMAKE_REQUIRED_LIBRARIES pthread)
endif()

gs_cfg_generic_checks()

foreach(t short int long "long long" float double "void*")
  string(MAKE_C_IDENTIFIER "${t}" id)
  string(REPLACE "void_" "voidp" id "${id}")
  string(TOUPPER "${id}" ID)
  check_type_size("${t}" GS_SIZEOF_${ID})
  if(NOT GS_SIZEOF_${ID})
    message(FATAL_ERROR "Cannot find sizeof(${t}).")
  endif()
  set(GS_CFG_SIZEOF_${ID} ${GS_SIZEOF_${ID}})
endforeach()
gs_cfg_compute_int(GS_CFG_ALIGNOF_OBJC_OBJECT
  "_Alignof(struct { void *isa; })" "stddef.h")

gs_cfg_set(STDC_HEADERS 1)
foreach(p BUGREPORT NAME STRING TARNAME URL VERSION)
  gs_cfg_set(PACKAGE_${p} "\"\"")
endforeach()

# Provided by the libobjc2 and libffi built here (configure checks the
# installed runtime; these hold for libobjc2 2.x and libffi 3.x).
foreach(n HAVE_OBJC_OBJC_H HAVE_OBJC_RUNTIME_H HAVE_OBJC_AUTORELEASEPOOLPUSH
          HAVE_OBJC_ENUMERATIONMUTATION HAVE_OBJC_SETPROPERTY
          HAVE_OBJC_SYNC_ENTER HAVE__BLOCK_COPY HAVE_INITIALIZE HAVE_LOAD_METHOD
          HAVE_UNEXPECTED HAVE_SET_UNCAUGHT_EXCEPTION_HANDLER HAVE_FORWARD2
          HAVE_OBJC_ROOT_CLASS_ATTRIBUTE USE_LIBFFI HAVE_FFI_PREP_CLOSURE_LOC
          CON_AUTOLOAD HAVE_GCC_ATOMIC_BUILTINS USE_ATOMIC_BUILTINS)
  gs_cfg_set(${n} 1)
endforeach()

# Run tests in configure; these are the results on x86 and AArch64.
gs_cfg_set(NEED_WORD_ALIGNMENT 0)
gs_cfg_set(VSPRINTF_RETURNS_LENGTH 1)
if(GS_CFG_HAVE_VASPRINTF)
  gs_cfg_set(VASPRINTF_RETURNS_LENGTH 1)
endif()

set(CMAKE_REQUIRED_FLAGS "-Werror")
gs_cfg_compiles(GS_CHK_VISIBILITY "
  #include <stdio.h>
  int foo() __attribute__ ((visibility(\"internal\")));
  int foo(){ return 1; }
  int main(){ return foo(); }")
unset(CMAKE_REQUIRED_FLAGS)
if(GS_CHK_VISIBILITY)
  gs_cfg_set(HAVE_VISIBILITY_ATTRIBUTE 1)
else()
  gs_cfg_set(HAVE_VISIBILITY_ATTRIBUTE 0)
endif()

gs_cfg_set(HAVE_PTS_STREAM_MODULES 0)
if(WIN32)
  gs_cfg_set(OPTION_NO_ENVIRONMENT 1)
  gs_cfg_set(HAVE_SLEEP 1)
  set(GS_CFG_EXTRA_SOURCE "#define GS_USE_WIN32_THREADS_AND_LOCKS 1\n#include \"${GSB}/Source/GSPThread.h\"\n")
  gs_cfg_compute_int(GS_SIZEOF_MUTEX_T "sizeof(gs_mutex_t)" "windows.h")
  gs_cfg_compute_int(GS_ALIGNOF_MUTEX_T "_Alignof(gs_mutex_t)" "windows.h")
  set(GS_CFG_EXTRA_SOURCE "")
  gs_cfg_compute_int(GS_SIZEOF_COND_T "sizeof(CONDITION_VARIABLE)" "windows.h")
  gs_cfg_compute_int(GS_ALIGNOF_COND_T "_Alignof(CONDITION_VARIABLE)" "windows.h")
  gs_cfg_compute_int(GS_SIZEOF_COND_MUTEX_T "sizeof(SRWLOCK)" "windows.h")
  gs_cfg_compute_int(GS_ALIGNOF_COND_MUTEX_T "_Alignof(SRWLOCK)" "windows.h")
  foreach(v SIZEOF_MUTEX_T ALIGNOF_MUTEX_T SIZEOF_COND_T ALIGNOF_COND_T
            SIZEOF_COND_MUTEX_T ALIGNOF_COND_MUTEX_T)
    if(NOT GS_${v})
      message(FATAL_ERROR "Cannot compute GS_${v} for Windows threads.")
    endif()
  endforeach()
  gs_cfg_set(SIZEOF_GS_MUTEX_T ${GS_SIZEOF_MUTEX_T})
  gs_cfg_set(ALIGNOF_GS_MUTEX_T ${GS_ALIGNOF_MUTEX_T})
  gs_cfg_set(SIZEOF_CONDITION_VARIABLE ${GS_SIZEOF_COND_T})
  gs_cfg_set(ALIGNOF_CONDITION_VARIABLE ${GS_ALIGNOF_COND_T})
  gs_cfg_set(SIZEOF_SRWLOCK ${GS_SIZEOF_COND_MUTEX_T})
  gs_cfg_set(ALIGNOF_SRWLOCK ${GS_ALIGNOF_COND_MUTEX_T})
  set(GS_HAVE_WIN32_THREADS 1)
else()
  gs_cfg_set(OPTION_NO_ENVIRONMENT 0)
  set(GS_HAVE_WIN32_THREADS 0)
  gs_cfg_compute_int(GS_SIZEOF_MUTEX_T "sizeof(pthread_mutex_t)" "pthread.h")
  gs_cfg_compute_int(GS_ALIGNOF_MUTEX_T "_Alignof(pthread_mutex_t)" "pthread.h")
  gs_cfg_compute_int(GS_SIZEOF_COND_T "sizeof(pthread_cond_t)" "pthread.h")
  gs_cfg_compute_int(GS_ALIGNOF_COND_T "_Alignof(pthread_cond_t)" "pthread.h")
  set(GS_SIZEOF_COND_MUTEX_T ${GS_SIZEOF_MUTEX_T})
  set(GS_ALIGNOF_COND_MUTEX_T ${GS_ALIGNOF_MUTEX_T})
  foreach(v SIZEOF_MUTEX_T ALIGNOF_MUTEX_T SIZEOF_COND_T ALIGNOF_COND_T)
    if(NOT GS_${v})
      message(FATAL_ERROR "Cannot compute GS_${v} for pthreads.")
    endif()
  endforeach()
  gs_cfg_set(SIZEOF_PTHREAD_MUTEX_T ${GS_SIZEOF_MUTEX_T})
  gs_cfg_set(ALIGNOF_PTHREAD_MUTEX_T ${GS_ALIGNOF_MUTEX_T})
  gs_cfg_set(SIZEOF_PTHREAD_COND_T ${GS_SIZEOF_COND_T})
  gs_cfg_set(ALIGNOF_PTHREAD_COND_T ${GS_ALIGNOF_COND_T})
  check_struct_has_member("pthread_mutex_t" "__data.__owner" "pthread.h"
    GS_CHK_MUTEX_OWNER LANGUAGE C)
  if(GS_CHK_MUTEX_OWNER)
    gs_cfg_set(HAVE_PTHREAD_MUTEX_OWNER 1)
  endif()
  gs_cfg_compiles(GS_CHK_SETNAME_GLIBC "#include <pthread.h>
    int main(void) { pthread_setname_np(pthread_self(), \"name\"); return 0; }")
  gs_cfg_compiles(GS_CHK_SETNAME_NETBSD "#include <pthread.h>
    int main(void) { pthread_setname_np(pthread_self(), \"%s\", \"name\"); return 0; }")
  if(GS_CHK_SETNAME_GLIBC)
    gs_cfg_set(PTHREAD_SETNAME "(a) pthread_setname_np(pthread_self(),a)")
  elseif(GS_CHK_SETNAME_NETBSD)
    gs_cfg_set(PTHREAD_SETNAME "(a) pthread_setname_np(pthread_self(),\"%s\",a)")
  endif()
  # PTHREAD_GETNAME stays undefined: in configure.ac 1.32 the m4 quoting turns
  # the test into "char name16;", so the check never passes and an autotools
  # build never defines it. Keep the upstream result.

  # Linux /proc and C library details (run tests in configure).
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    gs_cfg_set(HAVE_PROCFS 1)
    gs_cfg_set(PROCFS_EXE_LINK "\"/proc/self/exe\"")
    gs_cfg_set(CMDLINE_TERMINATED 1)
    gs_cfg_compiles(GS_CHK_GETTID "#define _GNU_SOURCE
      #include <unistd.h>
      #include <sys/syscall.h>
      int main(void) { return syscall(SYS_gettid) == -1; }")
    if(GS_CHK_GETTID)
      gs_cfg_set(HAVE_GETTID 1)
    endif()
    gs_cfg_compiles(GS_CHK_PIN "#include <string.h>
      int main(int argc, char **argv) {
        extern char *program_invocation_name;
        return strcmp(program_invocation_name, argv[0]); }")
    if(GS_CHK_PIN)
      gs_cfg_set(HAVE_PROGRAM_INVOCATION_NAME 1)
    endif()
    # glibc's iconv works with //TRANSLIT.
    check_symbol_exists(iconv_open "iconv.h" GS_CHK_ICONV)
    if(GS_CHK_ICONV)
      gs_cfg_set(HAVE_ICONV 1)
    endif()
  endif()

  gs_cfg_compiles(GS_CHK_GHBN6 "#include <stdlib.h>
    #include <netdb.h>
    int main(void) { int r = gethostbyname_r((const char *)NULL,
      (struct hostent *)NULL, (char *)NULL, (int)0, (struct hostent **)NULL,
      (int *)NULL); return r; }")
  check_symbol_exists(gethostbyname_r "stdlib.h;netdb.h" GS_CHK_DECL_GHBN)
  if(GS_CHK_DECL_GHBN)
    gs_cfg_set(HAVE_DECL_GETHOSTBYNAME_R 1)
  else()
    gs_cfg_set(HAVE_DECL_GETHOSTBYNAME_R 0)
  endif()
  if(GS_CHK_GHBN6)
    gs_cfg_set(HAVE_GETHOSTBYNAME_R 1)
    gs_cfg_set(GS_GETHOSTBYNAME_R_ARGS 6)
  endif()
  gs_cfg_compiles(GS_CHK_LANGINFO "#include <langinfo.h>
    int main(void) { char *cs = nl_langinfo(CODESET); return !cs; }")
  if(GS_CHK_LANGINFO)
    gs_cfg_set(HAVE_LANGINFO_CODESET 1)
  endif()
  gs_cfg_compiles(GS_CHK_GECOS "#include <pwd.h>
    int main(void) { struct passwd p; p.pw_gecos = 0; return 0; }")
  if(GS_CHK_GECOS)
    gs_cfg_set(HAVE_PW_GECOS_IN_PASSWD 1)
  endif()
  if(GS_CFG_HAVE_SETPGRP)
    gs_cfg_compiles(GS_CHK_SETPGRP_VOID "#include <unistd.h>
      int main(void) { return setpgrp(); }")
    if(GS_CHK_SETPGRP_VOID)
      gs_cfg_set(SETPGRP_VOID 1)
    endif()
  endif()
  if(GS_CFG_HAVE_POLL_H AND GS_CFG_HAVE_POLL)
    gs_cfg_set(HAVE_POLL_F 1)
  endif()
  if(GS_CFG_HAVE_UNWIND_H AND GS_CFG_HAVE__UNWIND_GETIP)
    gs_cfg_set(WITH_UNWIND 1)
  endif()
endif()

check_symbol_exists(strerror_r "string.h" GS_CHK_DECL_STRERROR_R)
if(GS_CHK_DECL_STRERROR_R)
  gs_cfg_set(HAVE_DECL_STRERROR_R 1)
  gs_cfg_set(HAVE_STRERROR_R 1)
  gs_cfg_compiles(GS_CHK_STRERROR_R_CHAR_P "#include <string.h>
    int main(void) { char buf[100]; char x = *strerror_r(0, buf, sizeof buf);
      char *p = strerror_r(0, buf, sizeof buf); return !p || !x; }")
  if(GS_CHK_STRERROR_R_CHAR_P)
    gs_cfg_set(STRERROR_R_CHAR_P 1)
  endif()
else()
  gs_cfg_set(HAVE_DECL_STRERROR_R 0)
endif()

# register_printf_function (NSString's %@): configure runs config.printf.c and
# config.wprintf.c; a cross build trusts glibc, as configure's cross defaults.
check_function_exists(register_printf_function GS_CHK_REGISTER_PRINTF)
if(GS_CHK_REGISTER_PRINTF)
  if(CMAKE_CROSSCOMPILING)
    set(GS_CHK_PRINTF_RUNS 1)
    set(GS_CHK_WPRINTF_RUNS 1)
  else()
    check_c_source_runs("#include \"${GSB}/config/config.printf.c\""
      GS_CHK_PRINTF_RUNS)
    check_c_source_runs("#include \"${GSB}/config/config.wprintf.c\""
      GS_CHK_WPRINTF_RUNS)
  endif()
  if(GS_CHK_PRINTF_RUNS)
    gs_cfg_set(HAVE_REGISTER_PRINTF_FUNCTION 1)
    if(GS_CHK_WPRINTF_RUNS)
      gs_cfg_set(HAVE_WIDE_PRINTF_FUNCTION 1)
    endif()
  endif()
endif()

gs_cfg_compiles(GS_CHK_LCONV "#include <locale.h>
  int main(void) { struct lconv l; l.currency_symbol = NULL; return 0; }")
if(GS_CHK_LCONV)
  gs_cfg_set(HAVE_CURRENCY_SYMBOL_IN_LCONV 1)
endif()
if(WIN32)
  set(_ss_inc "#include <winsock2.h>\n#include <ws2tcpip.h>")
else()
  set(_ss_inc "#include <sys/types.h>\n#include <sys/socket.h>")
endif()
gs_cfg_compiles(GS_CHK_SS "${_ss_inc}
  int main(void) { struct sockaddr_storage s; return sizeof s == 0; }")
if(GS_CHK_SS)
  gs_cfg_set(HAVE_STRUCT_SOCKADDR_STORAGE 1)
endif()
# AC_FUNC_FSEEKO
check_symbol_exists(fseeko "stdio.h" GS_CHK_FSEEKO)
if(GS_CHK_FSEEKO)
  gs_cfg_set(HAVE_FSEEKO 1)
endif()
# configure looks for gethostbyname only when gethostbyname_r is missing, and
# for sys/dir.h and friends only when dirent.h is missing (AC_HEADER_DIRENT).
if(GS_CFG_HAVE_GETHOSTBYNAME_R)
  unset(GS_CFG_HAVE_GETHOSTBYNAME)
endif()
if(GS_CFG_HAVE_DIRENT_H)
  unset(GS_CFG_HAVE_SYS_DIR_H)
  unset(GS_CFG_HAVE_SYS_NDIR_H)
  unset(GS_CFG_HAVE_NDIR_H)
endif()

# ICU
set(GS_HAVE_ICU 0)
set(GSB_ICU_LIBS "")
if(GNUSTEP_ICU)
  if(WIN32)
    check_include_file(icu.h GS_CHK_ICU_H)
    if(GS_CHK_ICU_H)
      set(GS_HAVE_ICU 1)
      gs_cfg_set(HAVE_ICU_H 1)
      set(GSB_ICU_LIBS icu)
    endif()
  else()
    find_library(GSB_ICU_I18N icui18n)
    find_library(GSB_ICU_UC icuuc)
    find_library(GSB_ICU_DATA icudata)
    set(_icu_ok TRUE)
    foreach(h uloc ulocdata ucol ucurr uregex ucal unorm2 unum udat udatpg
              ustring usearch ucnv ubrk utypes utext)
      string(TOUPPER "${h}" H)
      check_include_file("unicode/${h}.h" GS_CHK_ICU_${H})
      if(GS_CHK_ICU_${H})
        gs_cfg_set(HAVE_UNICODE_${H}_H 1)
      else()
        set(_icu_ok FALSE)
      endif()
    endforeach()
    if(_icu_ok AND GSB_ICU_I18N AND GSB_ICU_UC AND GSB_ICU_DATA)
      set(GS_HAVE_ICU 1)
      set(GSB_ICU_LIBS ${GSB_ICU_I18N} ${GSB_ICU_UC} ${GSB_ICU_DATA})
    endif()
  endif()
  if(NOT GS_HAVE_ICU)
    message(STATUS "gnustep-base: ICU not found, building without it")
  endif()
endif()

# Paths compiled into the library.  GNUstep.conf is found next to the base
# library (next to the program when it is linked statically), and every path
# without a config file is relative to that directory too, so a program and
# its DLLs can be moved together with a GNUstep folder.
gs_cfg_set(GNUSTEP_TARGET_CONFIG_FILE "\"./GNUstep.conf\"")
gs_cfg_set(GNUSTEP_TARGET_USER_CONFIG_FILE "\".GNUstep.conf\"")
gs_cfg_set(GNUSTEP_TARGET_USER_DEFAULTS_DIR "\"GNUstep/Defaults\"")
gs_cfg_set(GNUSTEP_TARGET_MAKEFILES "\"./GNUstep/Makefiles\"")
foreach(domain SYSTEM LOCAL NETWORK)
  if(domain STREQUAL "SYSTEM")
    set(root "./GNUstep")
  else()
    set(root "./GNUstep/Local")
  endif()
  set(lib "${root}/Library")
  gs_cfg_set(GNUSTEP_TARGET_${domain}_APPS "\"${root}/Applications\"")
  gs_cfg_set(GNUSTEP_TARGET_${domain}_ADMIN_APPS "\"${root}/Applications/Admin\"")
  gs_cfg_set(GNUSTEP_TARGET_${domain}_WEB_APPS "\"${root}/WebApplications\"")
  gs_cfg_set(GNUSTEP_TARGET_${domain}_TOOLS "\"${root}/Tools\"")
  gs_cfg_set(GNUSTEP_TARGET_${domain}_ADMIN_TOOLS "\"${root}/Tools/Admin\"")
  gs_cfg_set(GNUSTEP_TARGET_${domain}_LIBRARY "\"${lib}\"")
  gs_cfg_set(GNUSTEP_TARGET_${domain}_HEADERS "\"${lib}/Headers\"")
  gs_cfg_set(GNUSTEP_TARGET_${domain}_LIBRARIES "\"${lib}/Libraries\"")
  gs_cfg_set(GNUSTEP_TARGET_${domain}_RESOURCES "\"${lib}/Tools/Resources\"")
  gs_cfg_set(GNUSTEP_TARGET_${domain}_SERVICES "\"${lib}/Services\"")
  gs_cfg_set(GNUSTEP_TARGET_${domain}_DOC "\"${lib}/Documentation\"")
  gs_cfg_set(GNUSTEP_TARGET_${domain}_DOC_INFO "\"${lib}/Documentation/info\"")
  gs_cfg_set(GNUSTEP_TARGET_${domain}_DOC_MAN "\"${lib}/Documentation/man\"")
  gs_cfg_set(GNUSTEP_TARGET_${domain}_USERS_DIR "\"\"")
endforeach()
foreach(p APPS:/Applications ADMIN_APPS:/Applications/Admin WEB_APPS:
          TOOLS:/Tools ADMIN_TOOLS:/Tools/Admin LIBRARY:/Library
          HEADERS:/Library/Headers LIBRARIES:/Library/Libraries
          RESOURCES:/Library/Tools/Resources SERVICES:/Library/Services
          DOC:/Library/Documentation DOC_INFO:/Library/Documentation/info
          DOC_MAN:/Library/Documentation/man)
  string(REPLACE ":" ";" p "${p}")
  list(GET p 0 k)
  list(LENGTH p n)
  set(v "")
  if(n GREATER 1)
    list(GET p 1 v)
  endif()
  gs_cfg_set(GNUSTEP_TARGET_USER_DIR_${k} "\"${v}\"")
endforeach()

gs_cfg_write_config_h("${GSB}/Headers/GNUstepBase/config.h.in"
  "${GSB_GEN}/config.h")

# --- dynamic-load.h -------------------------------------------------------------
if(WIN32)
  set(GS_DYNAMIC_LINKER win32)
else()
  set(GS_DYNAMIC_LINKER simple)
endif()
file(READ "${GSB}/Source/${GS_DYNAMIC_LINKER}-load.h" _dl)
gs_write_if_changed("${GSB_GEN}/dynamic-load.h" "${_dl}")

# --- GSConfig.h ---------------------------------------------------------------
set(GS_PASS_ARGUMENTS 0)
set(GS_FAKE_MAIN 0)
include(TestBigEndian)
test_big_endian(GS_BIGENDIAN)
if(GS_BIGENDIAN)
  set(GS_WORDS_BIGENDIAN 1)
else()
  set(GS_WORDS_BIGENDIAN 0)
endif()
set(ac_cv_sizeof_short ${GS_CFG_SIZEOF_SHORT})
set(ac_cv_sizeof_int ${GS_CFG_SIZEOF_INT})
set(ac_cv_sizeof_long ${GS_CFG_SIZEOF_LONG})
set(ac_cv_sizeof_long_long ${GS_CFG_SIZEOF_LONG_LONG})
set(ac_cv_sizeof_float ${GS_CFG_SIZEOF_FLOAT})
set(ac_cv_sizeof_double ${GS_CFG_SIZEOF_DOUBLE})
set(ac_cv_sizeof_voidp ${GS_CFG_SIZEOF_VOIDP})

# The type choices of configure.ac, in its order.
function(gs_pick_int out_s out_u size)
  foreach(t short int long "long long")
    string(MAKE_C_IDENTIFIER "${t}" id)
    if(t STREQUAL "long long")
      set(id long_long)
    endif()
    if("${ac_cv_sizeof_${id}}" STREQUAL "${size}")
      set(${out_s} "signed ${t}" PARENT_SCOPE)
      set(${out_u} "unsigned ${t}" PARENT_SCOPE)
      return()
    endif()
  endforeach()
  set(${out_s} "" PARENT_SCOPE)
endfunction()
set(GS_SINT8 "signed char")
set(GS_UINT8 "unsigned char")
gs_pick_int(GS_SINT16 GS_UINT16 2)
# configure tries int, long, short for 32 bits and int, long, long long for 64.
foreach(t int long short)
  if(ac_cv_sizeof_${t} EQUAL 4)
    set(GS_SINT32 "signed ${t}")
    set(GS_UINT32 "unsigned ${t}")
    break()
  endif()
endforeach()
set(GS_HAVE_I64 1)
foreach(t int long long_long)
  if(ac_cv_sizeof_${t} EQUAL 8)
    string(REPLACE "_" " " tn "${t}")
    set(GS_SINT64 "signed ${tn}")
    set(GS_UINT64 "unsigned ${tn}")
    break()
  endif()
endforeach()
set(GS_HAVE_I128 0)
set(GS_SINT128 "struct { gsu8 a[16]; }")
set(GS_UINT128 "struct { gsu8 a[16]; }")
set(GS_FLT32 float)
set(GS_FLT64 double)
foreach(t int long long_long)
  if(ac_cv_sizeof_${t} EQUAL ac_cv_sizeof_voidp)
    string(REPLACE "_" " " tn "${t}")
    set(GS_SADDR "${tn}")
    set(GS_UADDR "unsigned ${tn}")
    break()
  endif()
endforeach()
foreach(v SINT16 SINT32 SINT64 SADDR)
  if(NOT GS_${v})
    message(FATAL_ERROR "Cannot pick a type for GS_${v}.")
  endif()
endforeach()
function(gs_gsc_size out size)
  math(EXPR bits "${size} * 8")
  set(${out} "_GSC_I${bits}" PARENT_SCOPE)
endfunction()
gs_gsc_size(_GSC_S_SHT ${ac_cv_sizeof_short})
gs_gsc_size(_GSC_S_INT ${ac_cv_sizeof_int})
gs_gsc_size(_GSC_S_LNG ${ac_cv_sizeof_long})
gs_gsc_size(_GSC_S_LNG_LNG ${ac_cv_sizeof_long_long})
set(INCLUDE_INTTYPES "#include <inttypes.h>")
foreach(t INT8 UINT8 INT16 UINT16 INT32 UINT32 INT64 UINT64 INTPTR UINTPTR)
  set(DEFINE_${t}_T "")
endforeach()
set(BUGGY_PTR_LIMITS 0)
set(USE_ZLIB 0)
set(USE_GMP 0)
set(NX_CONST_STRING_CLASS NSConstantString)
set(GS_SIZEOF_COND_T ${GS_SIZEOF_COND_T})
set(OBJC2RUNTIME 1)
set(BASE_NATIVE_OBJC_EXCEPTIONS 1)
set(GS_NONFRAGILE 1)
foreach(v LIBXML GNUTLS AVAHI MDNS LIBCURL LIBDISPATCH LIBDISPATCH_RUNLOOP)
  set(HAVE_${v} 0)
endforeach()
set(HAVE_ICU ${GS_HAVE_ICU})
set(OBJCFASTENUMERATION 1)
set(OBJCSETFASTENUMERATION 0)
set(GS_HAVE_NSURLSESSION 0)
set(GS_HAVE_OBJC_ROOT_CLASS_ATTR 1)
set(HAVE_WIN32_THREADS_AND_LOCKS ${GS_HAVE_WIN32_THREADS})
set(VERSION ${GSB_VERSION})
set(MAJOR_VERSION ${GSB_MAJOR_VERSION})
set(MINOR_VERSION ${GSB_MINOR_VERSION})
set(SUBMINOR_VERSION ${GSB_SUBMINOR_VERSION})
set(GCC_VERSION ${GSB_GCC_VERSION})
# <WinSDKVer.h> is spelled as the Windows SDK file is named (winsdkver.h), so
# the header also works on case-sensitive file systems (MSVC cross builds).
file(READ "${GSB}/Headers/GNUstepBase/GSConfig.h.in" _gsc)
string(REPLACE "<WinSDKVer.h>" "<winsdkver.h>" _gsc "${_gsc}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/GSConfig.h.in.tmp" "${_gsc}")
configure_file("${CMAKE_CURRENT_BINARY_DIR}/GSConfig.h.in.tmp"
  "${GSB_GEN}/GNUstepBase/GSConfig.h" @ONLY)

# Info-gnustep.plist (Source/Makefile.postamble)
gs_write_if_changed("${GSB_GEN}/Info-gnustep.plist" "{
  NSExecutable = \"gnustep-base\";
  NSPrincipalClass = \"NSObject\";
  GSBundleShortVersionString = \"${GSB_VERSION}\";
  GSBundleVersion = ${GSB_VERSION_NUMBER};
  CFBundleShortVersionString = \"${GSB_VERSION}\";
  CFBundleVersion = ${GSB_VERSION_NUMBER};
}
")

# --- The library --------------------------------------------------------------
# FlsAlloc callbacks must be WINAPI (stdcall on x86). Upstream marks its other
# thread-key destructors GS_WINAPI but not these two, so i686 Windows fails to
# compile them (and would call them with the wrong convention). The fixed
# copies keep the original line numbers and file name.
foreach(_f "NSBundle.m:localizationsMemoFree"
           "NSKeyValueCoding+Caching.m:_KVCThreadCacheFree")
  string(REPLACE ":" ";" _f "${_f}")
  list(GET _f 0 _file)
  list(GET _f 1 _fn)
  file(READ "${GSB}/Source/${_file}" _src)
  # A checkout with CRLF line endings must match too.
  if(NOT _src MATCHES "static void(\r?\n)${_fn}\\(")
    message(FATAL_ERROR "${_file}: ${_fn} not found for the GS_WINAPI fix")
  endif()
  string(REGEX REPLACE "static void(\r?\n)${_fn}\\("
    "static void GS_WINAPI\\1${_fn}(" _src "${_src}")
  gs_write_if_changed("${GSB_GEN}/Source/${_file}"
    "#line 1 \"${GSB}/Source/${_file}\"\n${_src}")
  list(FIND gsb_objc "${GSB}/Source/${_file}" _i)
  list(REMOVE_AT gsb_objc ${_i})
  list(INSERT gsb_objc ${_i} "${GSB_GEN}/Source/${_file}")
endforeach()
if(NOT GS_CFG_HAVE_INET_PTON)
  list(APPEND gsb_objc "${GSB}/Source/inet_pton.m")
endif()
if(NOT GS_CFG_HAVE_INET_NTOP)
  list(APPEND gsb_objc "${GSB}/Source/inet_ntop.m")
endif()

add_library(gnustep-base ${GNUSTEP_LINKAGE}
  ${gsb_objc} ${gsb_sub_objc} ${gsb_sub_c})
gs_set_output_name(gnustep-base gnustep-base)
# Also for a static library, so ffi.h comes from the libffi built here and
# not from the host.
target_link_libraries(gnustep-base PRIVATE objc ffi)

target_include_directories(gnustep-base PRIVATE
  "${GSB_GEN}" "${GSB}/Source" "${GSB}/Headers" "${OBJC2_INCLUDE_DIR}")
target_compile_definitions(gnustep-base PRIVATE
  GNUSTEP GNUSTEP_BASE_LIBRARY=1 GNUSTEP_RUNTIME=1 _NONFRAGILE_ABI=1
  _NATIVE_OBJC_EXCEPTIONS GSWARN GSDIAGNOSE)
if(GNUSTEP_LINKAGE STREQUAL "SHARED")
  if(WIN32)
    target_compile_definitions(gnustep-base PRIVATE
      GNUSTEP_WITH_DLL BUILD_libgnustep_base_DLL=1)
  endif()
else()
  target_compile_definitions(gnustep-base PRIVATE OBJC_STATIC)
endif()
target_compile_options(gnustep-base PRIVATE
  -fno-strict-aliasing -fexceptions -fblocks
  "$<$<COMPILE_LANGUAGE:OBJC,OBJCXX>:-fobjc-exceptions>"
  -fobjc-runtime=gnustep-2.2 -fconstant-string-class=NSConstantString
  -Wno-import -Wall -Wdeclaration-after-statement)
if(GNUSTEP_LINKAGE STREQUAL "STATIC" AND WIN32)
  # Blocks runtime symbols come from the static libobjc too. Only COFF marks
  # them dllimport, and only newer clang knows the flag.
  target_compile_options(gnustep-base PRIVATE -static-libclosure)
endif()
if(NOT WIN32)
  target_compile_options(gnustep-base PRIVATE -pthread)
endif()

# Per-directory flags as in the Makefile.preamble files.
set(_main_defs
  "GNUSTEP_TARGET_DIR=\".\""
  "GNUSTEP_TARGET_CPU=\"${GS_TARGET_CPU}\""
  "GNUSTEP_TARGET_OS=\"${GS_TARGET_OS}\""
  "GNUSTEP_IS_FLATTENED=\"yes\""
  "LIBRARY_COMBO=\"ng-gnu-gnu\""
  GNUSTEP_BASE_INTERNAL=1)
set_source_files_properties(${gsb_objc} PROPERTIES
  COMPILE_DEFINITIONS "${_main_defs};GNUSTEP_BASE_NEW_KVO=1"
  COMPILE_OPTIONS "-Wcast-align")
foreach(f IN LISTS gsb_sub_objc gsb_sub_c)
  if(f MATCHES "/Additions/")
    set_property(SOURCE "${f}" APPEND PROPERTY COMPILE_DEFINITIONS NO_GNUSTEP=1)
  endif()
endforeach()
# The UCRT has no strtok_r; its strtok_s has the same signature. NSHost.m
# uses strtok_r unconditionally when getaddrinfo is found.
if(GS_MSVC)
  set_property(SOURCE "${GSB}/Source/NSHost.m" APPEND PROPERTY
    COMPILE_DEFINITIONS strtok_r=strtok_s)
endif()
# Works around a clang miscompile of GSPrivateFormat (see configure.ac).
set_property(SOURCE "${GSB}/Source/GSFormat.m" APPEND PROPERTY
  COMPILE_OPTIONS "-mllvm;-enable-dfa-jump-thread=false")

# System libraries (gnustep-make's TARGET_SYSTEM_LIBS and configure's LIBS).
if(WIN32)
  set(GSB_SYSTEM_LIBS ws2_32 advapi32 comctl32 user32 comdlg32 mpr netapi32
    kernel32 shell32 ${GSB_ICU_LIBS})
else()
  set(GSB_SYSTEM_LIBS ${GSB_ICU_LIBS})
  foreach(l m dl rt)
    if(GS_CHK_LIB_${l})
      list(APPEND GSB_SYSTEM_LIBS ${l})
    endif()
  endforeach()
  list(APPEND GSB_SYSTEM_LIBS Threads::Threads)
endif()
if(GNUSTEP_LINKAGE STREQUAL "SHARED")
  target_link_libraries(gnustep-base PRIVATE ${GSB_SYSTEM_LIBS})
  if(WIN32)
    # On Windows @catch uses the C++ personality and __cxa_* routines, so the
    # DLL needs the C++ runtime (gnustep-make links it with the C++ driver too).
    set_target_properties(gnustep-base PROPERTIES LINKER_LANGUAGE CXX)
  endif()
  set_target_properties(gnustep-base PROPERTIES
    VERSION ${GSB_VERSION} SOVERSION ${GSB_INTERFACE})
  if(MINGW)
    set_target_properties(gnustep-base PROPERTIES PREFIX "lib")
  endif()
  if(NOT WIN32)
    # The bundled libffi is linked in; keep its symbols out of the dynamic
    # symbol table so they cannot preempt or be mistaken for a system libffi.
    target_link_options(gnustep-base PRIVATE "LINKER:--exclude-libs,libffi.a")
  endif()
else()
  gs_embed_defaultlibs(gnustep-base ${GSB_SYSTEM_LIBS})
  if(NOT WIN32)
    # COFF archives carry their system libraries as dependent-library
    # directives. ELF archives cannot, so list them for clang's driver, one
    # -l<name> per line next to the archive. A library found outside the
    # linker's default directories (e.g. ICU under /opt) also gets its
    # -L<dir>, listed first.
    set(_dirs "")
    set(_libs "")
    set(_implicit ${CMAKE_C_IMPLICIT_LINK_DIRECTORIES})
    foreach(l IN LISTS GSB_SYSTEM_LIBS)
      if(l STREQUAL "Threads::Threads")
        set(l pthread)
      elseif(IS_ABSOLUTE "${l}")
        get_filename_component(d "${l}" DIRECTORY)
        get_filename_component(dr "${d}" REALPATH)
        set(_std FALSE)
        foreach(i IN LISTS _implicit)
          get_filename_component(ir "${i}" REALPATH)
          if(dr STREQUAL ir)
            set(_std TRUE)
          endif()
        endforeach()
        if(NOT _std AND NOT "-L${d}" IN_LIST _dirs)
          list(APPEND _dirs "-L${d}")
        endif()
        get_filename_component(l "${l}" NAME_WE)
        string(REGEX REPLACE "^lib" "" l "${l}")
      endif()
      list(APPEND _libs "-l${l}")
    endforeach()
    set(_deps "")
    foreach(a IN LISTS _dirs _libs)
      string(APPEND _deps "${a}\n")
    endforeach()
    gs_write_if_changed("${GSB_GEN}/libgnustep-base.deps" "${_deps}")
    install(FILES "${GSB_GEN}/libgnustep-base.deps" DESTINATION "${GS_LIBDIR}")
  endif()
endif()

install(TARGETS gnustep-base
  RUNTIME DESTINATION "${GS_BINDIR}"
  LIBRARY DESTINATION "${GS_LIBDIR}"
  ARCHIVE DESTINATION "${GS_LIBDIR}")

# GNUstep.conf next to the base library points at the shared resources:
# bin/<triple>[/mt] on Windows, lib/<triple>[/mt] elsewhere.
string(REGEX REPLACE "[^/]+" ".." _up "${GS_BINDIR}")
gs_write_if_changed("${GSB_GEN}/GNUstep.conf"
"GNUSTEP_SYSTEM_LIBRARY=${_up}/share/GNUstep/Library
GNUSTEP_SYSTEM_HEADERS=${_up}/include
GNUSTEP_SYSTEM_TOOLS=${_up}/bin
GNUSTEP_LOCAL_LIBRARY=${_up}/share/GNUstep/Local/Library
GNUSTEP_NETWORK_LIBRARY=${_up}/share/GNUstep/Local/Library
")
install(FILES "${GSB_GEN}/GNUstep.conf" DESTINATION "${GS_BINDIR}")

install(FILES "${GSB_GEN}/GNUstepBase/GSConfig.h"
  DESTINATION "${GS_ARCH_INCDIR}/GNUstepBase")

if(GNUSTEP_INSTALL_HEADERS)
  list(REMOVE_ITEM gsb_base_headers GSConfig.h)
  list(TRANSFORM gsb_fnd_headers PREPEND "${GSB}/Headers/Foundation/")
  list(TRANSFORM gsb_base_headers PREPEND "${GSB}/Headers/GNUstepBase/")
  list(TRANSFORM gsb_cf_headers PREPEND "${GSB}/Headers/CoreFoundation/")
  install(FILES ${gsb_fnd_headers} DESTINATION include/Foundation)
  install(FILES ${gsb_base_headers} DESTINATION include/GNUstepBase)
  install(FILES ${gsb_cf_headers} DESTINATION include/CoreFoundation)

  set(_res "share/GNUstep/Library/Libraries/gnustep-base/Versions/${GSB_INTERFACE}/Resources")
  install(FILES "${GSB_GEN}/Info-gnustep.plist" DESTINATION "${_res}")
  foreach(d IN LISTS gsb_res_dirs)
    install(DIRECTORY "${GSB}/Resources/${d}" DESTINATION "${_res}")
  endforeach()
  foreach(lang IN LISTS gsb_res_languages)
    foreach(f IN LISTS gsb_res_localized)
      install(FILES "${GSB}/Resources/${lang}.lproj/${f}"
        DESTINATION "${_res}/${lang}.lproj")
    endforeach()
  endforeach()
  # NSTimeZones/Makefile.postamble unpacks the archive into the resources.
  install(CODE "
    file(REMOVE_RECURSE \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${_res}/NSTimeZones\")
    file(ARCHIVE_EXTRACT INPUT \"${GSB}/NSTimeZones/NSTimeZones.tar\"
      DESTINATION \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${_res}\")")
endif()
