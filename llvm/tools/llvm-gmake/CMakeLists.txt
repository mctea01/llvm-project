set(LLVM_LINK_COMPONENTS
  Support
  )

add_llvm_tool(llvm-gmake
  Applets.cpp
  Awk.cpp
  Builder.cpp
  JobServer.cpp
  Makefile.cpp
  Shell.cpp
  ShellParser.cpp
  System.cpp
  TextApplets.cpp
  llvm-gmake.cpp
  )
