# cmake -DIN=<file> -DOUT=<file> -DFROM=<text> -DTO=<text> -P replace.cmake
file(READ "${IN}" text)
string(REPLACE "${FROM}" "${TO}" text "${text}")
file(WRITE "${OUT}" "${text}")
