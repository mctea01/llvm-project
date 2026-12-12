set(LLVM_LINK_COMPONENTS
  MC
  MCParser
  Object
  Support
  TargetParser
  X86AsmParser
  X86Desc
  X86Info
  )

add_llvm_tool(llvm-nasm
  llvm-nasm.cpp
  FlatBinary.cpp
  )
