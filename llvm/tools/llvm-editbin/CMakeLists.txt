set(LLVM_LINK_COMPONENTS
  BinaryFormat
  Support
  )

add_llvm_tool(llvm-editbin
  llvm-editbin.cpp
  )
