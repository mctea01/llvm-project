set(LLVM_LINK_COMPONENTS
  Support
  )

add_llvm_tool(llvm-nmake
  Builder.cpp
  Makefile.cpp
  llvm-nmake.cpp
  )
