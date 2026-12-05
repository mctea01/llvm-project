set(LLVM_LINK_COMPONENTS
  Support
  )

add_llvm_tool(llvm-msvc-shim
  llvm-msvc-shim.cpp
  )
