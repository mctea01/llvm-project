set(LLVM_LINK_COMPONENTS
  MC
  MCDisassembler
  Support
  TargetParser
  X86Desc
  X86Disassembler
  X86Info
  )

# The NASM-style printer reads the X86 instruction flags (operand forms,
# immediate sizes, opcode maps) from the X86 target's own headers.
include_directories(
  ${LLVM_MAIN_SRC_DIR}/lib/Target/X86
  ${LLVM_BINARY_DIR}/lib/Target/X86
  )

add_llvm_tool(llvm-ndisasm
  llvm-ndisasm.cpp
  NasmInstFormatter.cpp

  DEPENDS
  intrinsics_gen
  X86CommonTableGen
  )
