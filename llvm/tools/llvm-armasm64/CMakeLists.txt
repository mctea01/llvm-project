set(LLVM_LINK_COMPONENTS
  AllTargetsAsmParsers
  AllTargetsDescs
  AllTargetsInfos
  BinaryFormat
  MC
  MCParser
  Object
  Support
  TargetParser
  )

add_llvm_tool(llvm-armasm64
  llvm-armasm64.cpp
  ArmasmTranslator.cpp
  )
