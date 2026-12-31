//===- Archive.cpp - Members of static libraries as targets ---------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Archive.h"
#include "llvm/Support/MemoryBuffer.h"
#include <chrono>
#include <ctime>

using namespace llvm;

namespace gmake {

bool splitMember(StringRef Name, StringRef &Lib, StringRef &Member) {
  size_t P = Name.find('(');
  if (P == StringRef::npos || !P || !Name.ends_with(")"))
    return false;
  Lib = Name.take_front(P);
  Member = Name.slice(P + 1, Name.size() - 1);
  return !Member.empty();
}

std::vector<ArchiveMember> archiveMembers(const std::string &Path) {
  std::vector<ArchiveMember> L;
  auto Buf = MemoryBuffer::getFile(Path, /*IsText=*/false,
                                   /*RequiresNullTerminator=*/false,
                                   /*IsVolatile=*/true);
  if (!Buf)
    return L;
  StringRef T = (*Buf)->getBuffer();
  bool Thin = T.starts_with("!<thin>\n");
  if (!Thin && !T.starts_with("!<arch>\n"))
    return L;
  StringRef Long; // the table of names that do not fit
  // Name 16, date 12, owner 6, group 6, mode 8, size 10 and "`\n".
  for (uint64_t At = 8; At + 60 <= T.size();) {
    StringRef H = T.substr(At, 60);
    uint64_t Size, Date = 0;
    if (!H.ends_with("`\n") ||
        H.substr(48, 10).trim(' ').getAsInteger(10, Size))
      break;
    H.substr(16, 12).trim(' ').getAsInteger(10, Date);
    StringRef Name = H.take_front(16).rtrim(' ');
    uint64_t Body = At + 60;
    bool Table = Name == "/" || Name == "//" || Name == "/SYM64/" ||
                 Name.starts_with("__.SYMDEF");
    if (Name == "//")
      Long = T.substr(Body, Size);
    size_t N;
    if (Name.starts_with("#1/") && !Name.substr(3).getAsInteger(10, N)) {
      Name = T.substr(Body, std::min<uint64_t>(N, Size)).split('\0').first;
      Table = Name.starts_with("__.SYMDEF");
    } else if (!Table && Name.starts_with("/") &&
               !Name.substr(1).getAsInteger(10, N)) {
      // Each ends with "/\n", or with a null in what link.exe writes.
      Name = Long.substr(N).take_until(
          [](char C) { return C == '\n' || C == '\0'; });
    }
    if (!Table) {
      Name.consume_back("/");
      ArchiveMember M;
      M.Name = Name.str();
      M.Time = sys::toTimePoint(static_cast<std::time_t>(Date));
      M.DateAt = At + 16;
      L.push_back(std::move(M));
    }
    // A thin archive holds only its tables.
    At = Body + (Thin && !Table ? 0 : Size + (Size & 1));
  }
  return L;
}

static StringRef fileName(StringRef P) {
#ifdef _WIN32
  size_t I = P.find_last_of("/\\");
#else
  size_t I = P.rfind('/');
#endif
  return I == StringRef::npos ? P : P.substr(I + 1);
}

const ArchiveMember *findMember(const std::vector<ArchiveMember> &L,
                                StringRef Name) {
  StringRef N = fileName(Name);
  for (const ArchiveMember &M : L) {
#ifdef _WIN32
    if (fileName(M.Name).equals_insensitive(N))
#else
    if (fileName(M.Name) == N)
#endif
      return &M;
  }
  return nullptr;
}

bool touchMember(const std::string &Path, StringRef Name) {
  std::vector<ArchiveMember> L = archiveMembers(Path);
  const ArchiveMember *M = findMember(L, Name);
  FileRef F = M ? openFile(Path, OpenMode::ReadWrite, nullptr) : nullptr;
  if (!F)
    return false;
  std::string Date = std::to_string(std::time(nullptr));
  Date.resize(12, ' ');
  // Reading is how a File moves on.
  char Buf[4096];
  for (uint64_t Left = M->DateAt; Left;) {
    long N = readFD(F->fd(), Buf, std::min<uint64_t>(Left, sizeof(Buf)));
    if (N <= 0)
      return false;
    Left -= N;
  }
  return writeFD(F->fd(), Date);
}

} // namespace gmake
