set(LLVM_LINK_COMPONENTS
  Support
  )

add_llvm_tool(llvm-gmake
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
  llvm-gmake.cpp
  )

# Shell functions may call themselves; Windows gives threads what this says.
if(MSVC)
  target_link_options(llvm-gmake PRIVATE /STACK:16777216)
elseif(MINGW)
  target_link_options(llvm-gmake PRIVATE -Wl,--stack,16777216)
endif()
