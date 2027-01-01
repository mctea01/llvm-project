set(LLVM_LINK_COMPONENTS
  Support
  )

add_llvm_tool(llvm-posix-utils
  Applets.cpp
  Archive.cpp
  Awk.cpp
  Builder.cpp
  Dates.cpp
  Diff.cpp
  Files.cpp
  Find.cpp
  Grep.cpp
  JobServer.cpp
  Makefile.cpp
  OutputSync.cpp
  PosixRegex.cpp
  Sed.cpp
  Shell.cpp
  ShellParser.cpp
  Signals.cpp
  System.cpp
  Tar.cpp
  TextApplets.cpp
  llvm-posix-utils.cpp
  )

# As GNU make.
add_llvm_tool_symlink(llvm-gmake llvm-posix-utils)

# Shell functions may call themselves; Windows gives threads what this says.
if(MSVC)
  target_link_options(llvm-posix-utils PRIVATE /STACK:16777216)
elseif(MINGW)
  target_link_options(llvm-posix-utils PRIVATE -Wl,--stack,16777216)
endif()
