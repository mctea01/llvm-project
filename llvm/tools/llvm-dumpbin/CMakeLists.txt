set(LLVM_LINK_COMPONENTS
  AllTargetsDescs
  AllTargetsDisassemblers
  AllTargetsInfos
  BinaryFormat
  MC
  MCDisassembler
  Object
  Support
  TargetParser
  )

add_llvm_tool(llvm-dumpbin
  llvm-dumpbin.cpp
  )
