# Test a CMake-style include at line 54.




















































include depend.make
!IF "$(FROM_DEPEND)" != "loaded"
!ERROR Missing dependency macro
!ENDIF
all:
	@echo PASS
