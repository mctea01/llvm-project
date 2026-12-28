# gnustep-make: the makefiles that projects with a GNUmakefile include, and
# gnustep-config, installed without its configure script.
#
# One copy of the makefiles serves every target of the sysroot:
#   share/GNUstep/Makefiles/             upstream's files, unchanged, and short
#                                        files that pick the variant
#   share/GNUstep/Makefiles/<triple>[/mt]/   config.make, filesystem.make, ...
#                                        what configure would have written
#   bin/<triple>[/mt]/                   gnustep-config, gnustep-tests,
#                                        openapp, opentool, debugapp
#   Local/<triple>[/mt]/                 where "make install" puts things
# The variant is GNUSTEP_VARIANT (<triple> or <triple>/mt), by default the
# first one that was installed (default-variant.conf).  All paths follow
# GNUSTEP_MAKEFILES, so the toolchain can be moved.

set(GSM "${GNUSTEP_MAKE_SOURCE_DIR}")
if(NOT EXISTS "${GSM}/config.make.in")
  message(FATAL_ERROR "GNUSTEP_MAKE_SOURCE_DIR (${GSM}) is not a gnustep-make source tree.")
endif()
set(_gen "${CMAKE_CURRENT_BINARY_DIR}/gnustep-make")
set(_variant "${GNUSTEP_TRIPLE}${GS_LIB_SUBDIR}")
set(_mk share/GNUstep/Makefiles)
string(REGEX REPLACE "[^/]+" ".." _up "${GS_TOOLDIR}")

file(STRINGS "${GSM}/Version" _lines REGEX "^GNUSTEP_MAKE_[A-Z]+_VERSION=")
foreach(l IN LISTS _lines)
  string(REGEX MATCH "^(GNUSTEP_MAKE_[A-Z]+_VERSION)=(.*)$" _ "${l}")
  set(${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
endforeach()
set(GNUSTEP_MAKE_VERSION
  "${GNUSTEP_MAKE_MAJOR_VERSION}.${GNUSTEP_MAKE_MINOR_VERSION}.${GNUSTEP_MAKE_SUBMINOR_VERSION}")

# --- What configure finds out ---------------------------------------------
# gnustep-make's names for the systems: "windows" is the MSVC ABI with clang
# and lld, "mingw32" is MinGW.
string(REGEX MATCH "^([^-]+)-([^-]+)-(.*)$" _ "${GNUSTEP_TRIPLE}")
set(clean_target_cpu "${CMAKE_MATCH_1}")
set(clean_target_vendor "${CMAKE_MATCH_2}")
set(clean_target_os "${CMAKE_MATCH_3}")
if(GS_MSVC)
  set(clean_target_os windows)
elseif(MINGW)
  set(clean_target_os mingw32)
endif()
if(clean_target_cpu MATCHES "^i[4-6]86$")
  set(clean_target_cpu ix86)
endif()
set(target "${GNUSTEP_TRIPLE}")
set(target_os "${clean_target_os}")

# The compiler of this toolchain knows the sysroot: it adds the runtime
# options, headers and library directories for Objective-C itself.
set(_cc_flags " --target=${GNUSTEP_TRIPLE}")
if(GS_MSVC)
  if(GNUSTEP_CRT STREQUAL "STATIC")
    string(APPEND _cc_flags " -fms-runtime-lib=static")
  else()
    string(APPEND _cc_flags " -fms-runtime-lib=dll")
  endif()
endif()
set(CC "\${GS_LLVM_BIN}clang${_cc_flags}")
set(CXX "\${GS_LLVM_BIN}clang++${_cc_flags}")
set(OBJCXX "${CXX}")
set(CPP "${CC} -E")
set(CLANG_CC yes)
set(CFLAGS "-g -O2")
set(CXXFLAGS "-g -O2")
set(OBJCFLAGS "")
set(OBJC_LIB_FLAG "")
set(BLOCKS_LIBS "")
set(CPPFLAGS "")
set(LDFLAGS "-fuse-ld=lld")
set(GNUSTEP_DEFAULT_DEBUG no)
set(EXEEXT "${CMAKE_EXECUTABLE_SUFFIX}")
set(OBJEXT o)
if(WIN32)
  set(LN_S "cp -pR")
else()
  set(LN_S "ln -s")
endif()
set(AR "\${GS_LLVM_BIN}llvm-ar")
set(RANLIB "\${GS_LLVM_BIN}llvm-ranlib")
set(NM "\${GS_LLVM_BIN}llvm-nm")
set(DLLTOOL "\${GS_LLVM_BIN}llvm-dlltool")
set(HOST_INSTALL "install -c -p")
set(INSTALL_PROGRAM "\${INSTALL}")
set(INSTALL_DATA "\${INSTALL} -m 644")
set(TAR tar)
set(LATEX2HTML "")
set(MAKE_WITH_INFO_FUNCTION yes)
set(cc_cppprecomp no)
set(cc_bundle yes)
set(cc_gnuruntime "")
set(objc_threaded "")
if(NOT WIN32)
  set(objc_threaded -lpthread)
endif()
set(BACKEND_BUNDLE yes)
set(INCLUDES "")
set(LIBS "")
set(LIB_DIR "")
set(SOLARIS_SHARED yes)
set(AUTO_DEPENDENCIES yes)
set(USE_OBJC_EXCEPTIONS yes)
set(USE_ARC yes)
set(GCC_WITH_PRECOMPILED_HEADERS yes)
set(GNUSTEP_ABSOLUTE_INSTALL_PATHS "")
set(OBJ_MERGE_CMD_FLAG -Wl,-r)
set(gs_cv_runtime_abi gnustep-2.2)
set(ac_cv_library_combo ng-gnu-gnu)
set(GNUSTEP_MAKE_STRICT_V2_MODE "")
set(GNUSTEP_FLATTENED yes)
set(GNUSTEP_IS_FLATTENED yes)
set(GNUSTEP_MULTI_PLATFORM "")
set(GNUSTEP_HAS_PKGCONFIG no)
set(GNUSTEP_MAKE_PARALLEL_BUILDING yes)
set(DEBUGGER lldb)
set(CYGWIN "")
set(MISSINGBASH "")
set(GREP grep)
# gnustep-tests: the first is for gsm_posix_tests, the others are its own.
foreach(v TESTPROG TESTNAMES TESTOPTS TESTRULES)
  set(${v} "@${v}@")
endforeach()
set(SHELLPROG /bin/sh)

# --- Where things are ------------------------------------------------------
# "${GS_SYSROOT}" reads the same in make and in sh.
set(_root "\${GS_SYSROOT}")
set(GNUSTEP_MAKEFILES "${_root}/${_mk}")
set(GNUSTEP_CONFIG_FILE "${_root}/${_mk}/${_variant}/GNUstep.conf")
set(GNUSTEP_USER_CONFIG_FILE ".GNUstep.conf")
set(GNUSTEP_USER_DEFAULTS_DIR "GNUstep/Defaults")
set(GNUSTEP_USER_DIR GNUstep)
set(GNUSTEP_SYSTEM_ROOT "${_root}")
foreach(domain LOCAL NETWORK)
  # NETWORK is LOCAL again, but for its library with GNUSTEP_WITH_GUI, below.
  set(_d "${_root}/Local/${_variant}")
  set(_l "${_d}/Library")
  set(GNUSTEP_${domain}_ROOT "${_d}")
  set(GNUSTEP_${domain}_APPS "${_d}/Applications")
  set(GNUSTEP_${domain}_ADMIN_APPS "${_d}/Applications/Admin")
  set(GNUSTEP_${domain}_WEB_APPS "${_l}/WebApplications")
  set(GNUSTEP_${domain}_TOOLS "${_d}/Tools")
  set(GNUSTEP_${domain}_ADMIN_TOOLS "${_d}/Tools/Admin")
  set(GNUSTEP_${domain}_LIBRARY "${_l}")
  set(GNUSTEP_${domain}_HEADERS "${_l}/Headers")
  set(GNUSTEP_${domain}_LIBRARIES "${_l}/Libraries")
  set(GNUSTEP_${domain}_RESOURCES "${_l}/Libraries/Resources")
  set(GNUSTEP_${domain}_DOC "${_l}/Documentation")
  set(GNUSTEP_${domain}_DOC_MAN "${_l}/Documentation/man")
  set(GNUSTEP_${domain}_DOC_INFO "${_l}/Documentation/info")
  set(GNUSTEP_${domain}_USERS_DIR "")
endforeach()
if(GNUSTEP_WITH_GUI)
  # As in GNUstep.conf: where the gnustep-back bundle is.
  set(GNUSTEP_NETWORK_LIBRARY "${_root}/${GS_ARCH_LIBRARY}")
endif()
set(_l "${_root}/share/GNUstep/Library")
set(GNUSTEP_SYSTEM_APPS "${_root}/share/GNUstep/Applications")
set(GNUSTEP_SYSTEM_ADMIN_APPS "${_root}/share/GNUstep/Applications/Admin")
set(GNUSTEP_SYSTEM_WEB_APPS "${_l}/WebApplications")
set(GNUSTEP_SYSTEM_TOOLS "${_root}/${GS_TOOLDIR}")
set(GNUSTEP_SYSTEM_ADMIN_TOOLS "${_root}/${GS_TOOLDIR}/Admin")
set(GNUSTEP_SYSTEM_LIBRARY "${_l}")
set(GNUSTEP_SYSTEM_HEADERS "${_root}/include")
set(GNUSTEP_SYSTEM_LIBRARIES "${_root}/${GS_LIBDIR}")
set(GNUSTEP_SYSTEM_RESOURCES "${_l}/Libraries")
set(GNUSTEP_SYSTEM_DOC "${_l}/Documentation")
set(GNUSTEP_SYSTEM_DOC_MAN "${_l}/Documentation/man")
set(GNUSTEP_SYSTEM_DOC_INFO "${_l}/Documentation/info")
set(GNUSTEP_SYSTEM_USERS_DIR "")
foreach(p APPS:/Applications ADMIN_APPS:/Applications/Admin
          WEB_APPS:/Library/WebApplications TOOLS:/Tools
          ADMIN_TOOLS:/Tools/Admin LIBRARY:/Library HEADERS:/Library/Headers
          LIBRARIES:/Library/Libraries RESOURCES:/Library/Libraries/Resources
          DOC:/Library/Documentation DOC_MAN:/Library/Documentation/man
          DOC_INFO:/Library/Documentation/info)
  string(REPLACE ":" ";" p "${p}")
  list(GET p 0 k)
  list(GET p 1 v)
  set(GNUSTEP_USER_DIR_${k} "GNUstep${v}")
endforeach()

# --- Files of the variant --------------------------------------------------
# The GPL asks for a note, with a date, in files that were changed.
set(GSM_CHANGED "# Changed on 2026-12-28 for this LLVM toolchain, by gnustep-make.cmake.\n")
set(GNUMAKE "\$(MAKE_COMMAND)")
configure_file("${GSM}/config.make.in" "${_gen}/config.make" @ONLY NEWLINE_STYLE UNIX)
# configure has no answer for strip; the host's may not know the target.
file(READ "${_gen}/config.make" _t)
string(REGEX REPLACE "\nSTRIP[ \t]*= strip" "\nSTRIP           = \${GS_LLVM_BIN}llvm-strip" _t "${_t}")
if(GS_MSVC)
  # target.make adds the import libraries of the CRT DLLs, the debug ones with
  # debug=yes.  clang chooses the CRT of the variant; a second one crashes.
  string(APPEND _t "
override TARGET_SYSTEM_LIBS = $(CONFIG_SYSTEM_LIBS) -lws2_32 -ladvapi32 \\
  -lcomctl32 -luser32 -lcomdlg32 -lmpr -lnetapi32 -lkernel32 -lshell32
")
endif()
gs_write_if_changed("${_gen}/config.make" "${GSM_CHANGED}${_t}")
set(GNUMAKE make)
foreach(f config-noarch.make filesystem.make filesystem.sh GNUstep.sh)
  configure_file("${GSM}/${f}.in" "${_gen}/${f}" @ONLY NEWLINE_STYLE UNIX)
endforeach()
# openapp and opentool have GNUstep.sh export everything.  gnustep-base reads
# the GNUstep.conf next to it only if GNUSTEP_CONFIG_FILE is not in the
# environment, and the file named here is not installed.
file(READ "${_gen}/GNUstep.sh" _t)
set(_from "  export GNUSTEP_CONFIG_FILE GNUSTEP_USER_CONFIG_FILE\n")
string(FIND "${_t}" "${_from}" _i)
if(_i EQUAL -1)
  message(FATAL_ERROR "gnustep-make: export of GNUSTEP_CONFIG_FILE not found in GNUstep.sh.in")
endif()
string(REPLACE "${_from}" "  export GNUSTEP_USER_CONFIG_FILE\n" _t "${_t}")
gs_write_if_changed("${_gen}/GNUstep.sh" "${GSM_CHANGED}${_t}")
install(FILES "${_gen}/config.make" "${_gen}/config-noarch.make"
  "${_gen}/filesystem.make" "${_gen}/filesystem.sh" "${_gen}/GNUstep.sh"
  DESTINATION "${_mk}/${_variant}")

# What gnustep-base and gnustep-gui add to gnustep-make: base.make.in and
# gui.make.in, with one addition: GNUSTEP_STATIC=yes links the static
# libraries of the sysroot, through clang's -static-libobjc.
set(NX_CONST_STRING_OBJCFLAGS -fconstant-string-class=NSConstantString)
set(OBJC2RUNTIME 1)
set(HAVE_GNUTLS 0)
set(HAVE_NEWKVO 1)
set(HAVE_MDNS 0)
set(HAVE_AVAHI 0)
set(BASE_NATIVE_OBJC_EXCEPTIONS 1)
foreach(p "HAVE_LIBXML|GNUSTEP_WITH_LIBXML2" "HAVE_ICU|GNUSTEP_ICU")
  string(REPLACE "|" ";" p "${p}")
  list(GET p 0 k)
  list(GET p 1 v)
  set(${k} 0)
  if(${v})
    set(${k} 1)
  endif()
endforeach()
set(LDIR_FLAGS "")
set(VERSION "${GSB_VERSION}")
string(REPLACE "." ";" _v "${GSB_VERSION}")
list(GET _v 0 MAJOR_VERSION)
list(GET _v 1 MINOR_VERSION)
list(GET _v 2 SUBMINOR_VERSION)
configure_file("${GNUSTEP_BASE_SOURCE_DIR}/base.make.in" "${_gen}/base.make" @ONLY NEWLINE_STYLE UNIX)
file(READ "${_gen}/base.make" _t)
string(APPEND _t "
ifeq ($(GNUSTEP_STATIC),yes)
  # A shared library of the project would bring a second runtime.
  # target.make sets shared and BUILD_DLL on Windows.
  ifeq ($(origin shared),undefined)
    override shared = no
    override BUILD_DLL = no
    ifeq ($(GNUSTEP_TARGET_OS),windows)
      # The name that -l looks for.
      override LIBRARY_NAME_WITH_LIB = $(LIBRARY_NAME_WITHOUT_LIB)
    endif
  endif
  # target.make adds -static, with which gnustep-base does not find its
  # resources on glibc.
  override STATIC_LDFLAGS =
  FND_LIBS =
  OBJC_LIBS =
  AUXILIARY_OBJCFLAGS += -static-libobjc
  LDFLAGS += -static-libobjc -fobjc-link-runtime
endif
")
if(MINGW)
  # Exceptions also need the C++ runtime, which clang knows.
  string(APPEND _t "
ifneq ($(GNUSTEP_STATIC),yes)
  OBJC_LIBS += -fobjc-link-runtime
endif
")
endif()
gs_write_if_changed("${_gen}/base.make" "${GSM_CHANGED}${_t}")
install(FILES "${_gen}/base.make" DESTINATION "${_mk}/${_variant}")
if(GNUSTEP_WITH_GUI)
  set(GNUSTEP_GUI_VERSION "${GSG_VERSION}")
  string(REPLACE "." ";" _v "${GSG_VERSION}")
  list(GET _v 0 GNUSTEP_GUI_MAJOR_VERSION)
  list(GET _v 1 GNUSTEP_GUI_MINOR_VERSION)
  list(GET _v 2 GNUSTEP_GUI_SUBMINOR_VERSION)
  configure_file("${GNUSTEP_GUI_SOURCE_DIR}/gui.make.in" "${_gen}/gui.make" @ONLY NEWLINE_STYLE UNIX)
  install(FILES "${_gen}/gui.make" DESTINATION "${_mk}/${_variant}")
endif()

# Scripts of the variant find the sysroot from where they are.
set(_sh_head "${GSM_CHANGED}GS_SYSROOT=`dirname \"$0\"`
GS_SYSROOT=`cd \"\${GS_SYSROOT}/${_up}\" && pwd`
GNUSTEP_VARIANT=${_variant}
export GS_SYSROOT GNUSTEP_VARIANT
GS_LLVM_BIN=\"\${GS_SYSROOT}/../../bin/\"
if [ ! -x \"\${GS_LLVM_BIN}clang\" ] && [ ! -x \"\${GS_LLVM_BIN}clang.exe\" ]; then
  GS_LLVM_BIN=
fi
")
# gnustep-tests is written for bash 4.3: an associative array, ((i+=1)),
# coproc, read -t and the time keyword.  The installed copy uses what every
# POSIX shell has, and does not print the time of each test.
function(gsm_posix_tests var)
  set(t "${${var}}")
  foreach(p
      [=[    trap -- "" SIGTERM 
    (       
      coproc read -t $timeout && wait "$!" || true
      kill $child 2> /dev/null 
    ) &     
    waiter=$!|    # Its output goes nowhere, so that nothing waits for the sleep.
    ( sleep $timeout; kill $child ) > /dev/null 2>&1 &
    waiter=$!]=]
      [=[; time with_timeout |; with_timeout ]=]
      [=[  @TESTPROG@ $@|  command test "$@"]=]
      [=[        declare -A TESTMAP|        TESTMAP=
        testmap()
        {
          for TESTFILE in $TESTMAP
          do
            case "$TESTFILE" in
              "$1="*) TESTFILE="${TESTFILE#*=}"; return;;
            esac
          done
          TESTFILE=
        }]=]
      [=[TESTMAP["$TESTNAME"]="$TESTFILE"|TESTMAP="$TESTMAP $TESTNAME=$TESTFILE"]=]
      [=[TESTFILE=${TESTMAP[$TESTNAME]}|testmap $TESTNAME]=]
      [=[((i+=1))|i=$((i+1))]=]
      [=[GSMAKEOPTIONS+=" --debug"|GSMAKEOPTIONS="$GSMAKEOPTIONS --debug"]=]
      [=[GSMAKEOPTIONS+=" --no-silent"|GSMAKEOPTIONS="$GSMAKEOPTIONS --no-silent"]=]
      [=[GSMAKEOPTIONS+=" messages=yes"|GSMAKEOPTIONS="$GSMAKEOPTIONS messages=yes"]=])
    # The last "|": the first part has "||" in one of them.
    string(FIND "${p}" "|" i REVERSE)
    string(SUBSTRING "${p}" 0 ${i} from)
    math(EXPR i "${i} + 1")
    string(SUBSTRING "${p}" ${i} -1 to)
    string(FIND "${t}" "${from}" i)
    if(i LESS 0)
      message(FATAL_ERROR "gnustep-make: '${from}' not found in gnustep-tests.in")
    endif()
    string(REPLACE "${from}" "${to}" t "${t}")
  endforeach()
  set(${var} "${t}" PARENT_SCOPE)
endfunction()
foreach(f gnustep-config openapp opentool TestFramework/gnustep-tests)
  set(_note "")
  configure_file("${GSM}/${f}.in" "${_gen}/${f}" @ONLY NEWLINE_STYLE UNIX)
  file(READ "${_gen}/${f}" _t)
  if(f MATCHES "gnustep-tests")
    gsm_posix_tests(_t)
    set(_note "# The bash syntax was replaced by that of a POSIX sh.\n")
  endif()
  string(REGEX REPLACE "^(#![^\n]*\n)" "\\1${_note}${_sh_head}" _t "${_t}")
  gs_write_if_changed("${_gen}/${f}" "${_t}")
  install(PROGRAMS "${_gen}/${f}" DESTINATION "${GS_TOOLDIR}")
endforeach()
install(PROGRAMS "${GSM}/debugapp" DESTINATION "${GS_TOOLDIR}")

if(NOT GNUSTEP_INSTALL_HEADERS)
  return()
endif()

# --- Files that every variant shares ---------------------------------------
set(_head "# Written by the toolchain's gnustep-make.cmake.\n")
gs_write_if_changed("${_gen}/top/config-noarch.make" "${_head}
ifeq ($(GNUSTEP_VARIANT),)
  include $(GNUSTEP_MAKEFILES)/default-variant.conf
endif
export GNUSTEP_VARIANT
ifeq ($(wildcard $(GNUSTEP_MAKEFILES)/$(GNUSTEP_VARIANT)/config-noarch.make),)
  $(error GNUSTEP_VARIANT=$(GNUSTEP_VARIANT) is not installed in $(GNUSTEP_MAKEFILES))
endif
GS_SYSROOT := $(abspath $(GNUSTEP_MAKEFILES)/../../..)
# The programs of this toolchain, or the ones on the PATH.
GS_LLVM_BIN := $(dir $(firstword $(wildcard $(abspath $(GS_SYSROOT)/../../bin)/clang $(abspath $(GS_SYSROOT)/../../bin)/clang.exe)))
# Rules call pl2link, plmerge and the like by name.  When the target is another
# system, the ones of a variant for this machine.
ifneq ($(GS_PATH_VARIANT),$(GNUSTEP_VARIANT))
  GS_TOOLDIR := $(GS_SYSROOT)/bin/$(GNUSTEP_VARIANT)
  ifeq ($(wildcard $(GS_TOOLDIR)/pl2link)$(OS),)
    GS_TOOLDIR += $(patsubst %/,%,$(dir $(firstword $(wildcard $(GS_SYSROOT)/bin/$(shell uname -m)-*-linux-*/pl2link))))
  endif
  ifneq ($(findstring ;,$(PATH))$(findstring \\,$(PATH)),)
    PATH := $(subst $() ,;,$(strip $(GS_TOOLDIR)));$(PATH)
  else
    # In MSYS2 the colon of D:/x would divide the list: /D/x.
    ifeq ($(OS),Windows_NT)
      GS_TOOLDIR := $(foreach d,$(GS_TOOLDIR),$(if $(findstring :/,$(d)),/$(subst :/,/,$(d)),$(d)))
    endif
    PATH := $(subst $() ,:,$(strip $(GS_TOOLDIR))):$(PATH)
  endif
  export PATH
  GS_PATH_VARIANT := $(GNUSTEP_VARIANT)
  export GS_PATH_VARIANT
endif
# cmd has no HOME, without which the user domain would be /GNUstep.  A path with
# spaces would divide the -I options.
ifeq ($(HOME)$(words $(USERPROFILE)),1)
  HOME := $(subst \\,/,$(USERPROFILE))
endif
include $(GNUSTEP_MAKEFILES)/$(GNUSTEP_VARIANT)/config-noarch.make
")
foreach(f config.make filesystem.make)
  gs_write_if_changed("${_gen}/top/${f}"
    "${_head}include $(GNUSTEP_MAKEFILES)/$(GNUSTEP_VARIANT)/${f}\n")
endforeach()
foreach(f base gui)
  gs_write_if_changed("${_gen}/additional/${f}.make"
    "${_head}-include $(GNUSTEP_MAKEFILES)/$(GNUSTEP_VARIANT)/${f}.make\n")
  install(FILES "${_gen}/additional/${f}.make" DESTINATION "${_mk}/Additional")
endforeach()
gs_write_if_changed("${_gen}/top/GNUstep.sh" "${_head}# Read it with \". GNUstep.sh\"; GNUSTEP_VARIANT picks the target.
if [ -z \"$GNUSTEP_MAKEFILES\" ]; then
  GNUSTEP_MAKEFILES=\"${CMAKE_INSTALL_PREFIX}/${_mk}\"
fi
if [ -z \"$GNUSTEP_VARIANT\" ]; then
  . \"$GNUSTEP_MAKEFILES/default-variant.conf\"
fi
GS_SYSROOT=`cd \"$GNUSTEP_MAKEFILES/../../..\" && pwd`
export GNUSTEP_MAKEFILES GNUSTEP_VARIANT GS_SYSROOT
. \"$GNUSTEP_MAKEFILES/$GNUSTEP_VARIANT/GNUstep.sh\"
")
gs_write_if_changed("${_gen}/top/filesystem.sh"
  "${_head}. \"$GNUSTEP_MAKEFILES/$GNUSTEP_VARIANT/filesystem.sh\"\n")
foreach(f fixpath.sh executable.template)
  configure_file("${GSM}/${f}.in" "${_gen}/top/${f}" @ONLY NEWLINE_STYLE UNIX)
endforeach()
file(GLOB _top "${_gen}/top/*.make" "${_gen}/top/*.sh")
list(REMOVE_ITEM _top "${_gen}/top/fixpath.sh")
install(FILES ${_top} DESTINATION "${_mk}")
install(PROGRAMS "${_gen}/top/fixpath.sh" "${_gen}/top/executable.template"
  DESTINATION "${_mk}")

# The variant that was installed first stays the default.
gs_write_if_changed("${_gen}/default-variant.conf"
  "# The default of GNUSTEP_VARIANT; make and sh read this file.
GNUSTEP_VARIANT=${_variant}
")
install(CODE "
  set(_dir \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${_mk}\")
  set(_old \"\")
  if(EXISTS \"\${_dir}/default-variant.conf\")
    file(STRINGS \"\${_dir}/default-variant.conf\" _old REGEX \"^GNUSTEP_VARIANT=\")
    string(REGEX REPLACE \"^GNUSTEP_VARIANT=\" \"\" _old \"\${_old}\")
  endif()
  if(_old STREQUAL \"\" OR NOT EXISTS \"\${_dir}/\${_old}/config.make\")
    file(INSTALL \"${_gen}/default-variant.conf\" DESTINATION \"\${_dir}\")
  endif()
")

# The lists of GNUmakefile.in.
set(GSMK__NAMES "")
gs_make_read("${GSM}/GNUmakefile.in")
foreach(p MAKE_FILES: MASTER_MAKE_FILES:/Master INSTANCE_MAKE_FILES:/Instance
          INSTANCE_SHARED_MAKE_FILES:/Instance/Shared
          INSTANCE_DOC_MAKE_FILES:/Instance/Documentation
          TEST_FRAMEWORK_FILES:/TestFramework)
  string(REGEX MATCH "^([^:]*):(.*)$" _ "${p}")
  set(_dir "${CMAKE_MATCH_2}")
  gs_make_words(_files ${CMAKE_MATCH_1})
  list(TRANSFORM _files PREPEND "${GSM}${_dir}/")
  install(FILES ${_files} DESTINATION "${_mk}${_dir}")
endforeach()
install(FILES "${GSM}/lsan-suppressions" "${GSM}/nsi-app.template"
  DESTINATION "${_mk}")
foreach(f config.guess config.sub install-sh mkinstalldirs clean_cpu.sh
          clean_os.sh clean_vendor.sh cpu.sh os.sh vendor.sh
          print_unique_pathlist.sh relative_path.sh strip_makefiles.sh
          app-wrapper.template java-executable.template bake_debian_files.sh)
  install(PROGRAMS "${GSM}/${f}" DESTINATION "${_mk}")
endforeach()
install(PROGRAMS "${GSM}/TestFramework/Summary.sh" DESTINATION "${_mk}/TestFramework")
install(FILES "${GSM}/COPYING" DESTINATION share/GNUstep/licenses/gnustep-make)
