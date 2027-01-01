//===- Tar.cpp - tar and gzip ---------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Files.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/Support/CRC.h"
#include "llvm/Support/Compression.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Signals.h"
#include <array>
#include <set>

#ifndef _WIN32
#include <grp.h>
#include <pwd.h>
#include <unistd.h>
#endif

using namespace llvm;
namespace fs = llvm::sys::fs;

namespace gmake {

//===----------------------------------------------------------------------===//
// gzip (RFC 1951 and 1952)
//===----------------------------------------------------------------------===//

/// Compresses with the deflate data of LLVM's zlib support, or stores the data
/// when LLVM is built without it.  The header has no name and no time, so the
/// same input always gives the same file.
std::string gzipCompress(StringRef In, int Level) {
  auto LE = [](uint32_t V, unsigned N) {
    std::string R;
    for (unsigned I = 0; I < N; ++I)
      R += static_cast<char>(V >> (8 * I));
    return R;
  };
  std::string Out("\x1f\x8b\x08\0\0\0\0\0\0\xff", 10);
  if (compression::zlib::isAvailable()) {
    SmallVector<uint8_t, 0> Z;
    compression::zlib::compress(arrayRefFromStringRef(In), Z, Level);
    // The zlib header has 2 bytes, its checksum 4.
    Out.append(Z.begin() + 2, Z.end() - 4);
  } else {
    size_t I = 0;
    do {
      size_t N = std::min<size_t>(In.size() - I, 0xffff);
      Out += static_cast<char>(I + N == In.size());
      Out += LE(N, 2) + LE(~N, 2) + In.substr(I, N).str();
      I += N;
    } while (I < In.size());
  }
  return Out + LE(llvm::crc32(arrayRefFromStringRef(In)), 4) +
         LE(static_cast<uint32_t>(In.size()), 4);
}

namespace {
/// Expands one stream of deflate data.
class Inflater {
public:
  Inflater(StringRef In, std::string &Out) : In(In), Out(Out) {}
  bool run();
  size_t used() const { return Pos; }

private:
  StringRef In;
  std::string &Out;
  size_t Pos = 0;
  uint64_t Bits = 0;
  unsigned Have = 0;
  bool Bad = false;

  struct Codes {
    std::array<uint16_t, 16> Count = {}; // codes of each length
    std::array<uint16_t, 320> Symbols = {};
  };
  static bool make(Codes &C, ArrayRef<uint8_t> Lengths);
  unsigned take(unsigned N) {
    while (Have < N) {
      if (Pos >= In.size()) {
        Bad = true;
        return 0;
      }
      Bits |= uint64_t(static_cast<unsigned char>(In[Pos++])) << Have;
      Have += 8;
    }
    unsigned V = static_cast<unsigned>(Bits & ((uint64_t(1) << N) - 1));
    Bits >>= N;
    Have -= N;
    return V;
  }
  int symbol(const Codes &C) {
    // Canonical codes: count up length by length.
    int Code = 0, First = 0, Index = 0;
    for (unsigned L = 1; L < 16; ++L) {
      Code |= static_cast<int>(take(1));
      if (Bad)
        return -1;
      int N = C.Count[L];
      if (Code - N < First)
        return C.Symbols[Index + (Code - First)];
      Index += N;
      First = (First + N) << 1;
      Code <<= 1;
    }
    return -1;
  }
  bool block(const Codes &Lit, const Codes &Dist);
  bool dynamic();
};
} // namespace

bool Inflater::make(Codes &C, ArrayRef<uint8_t> Lengths) {
  C = Codes();
  for (uint8_t L : Lengths)
    ++C.Count[L];
  C.Count[0] = 0;
  int Left = 1;
  for (unsigned L = 1; L < 16; ++L) {
    Left = Left * 2 - C.Count[L];
    if (Left < 0)
      return false;
  }
  std::array<uint16_t, 16> At = {};
  for (unsigned L = 1; L < 15; ++L)
    At[L + 1] = At[L] + C.Count[L];
  for (size_t S = 0; S < Lengths.size(); ++S)
    if (Lengths[S])
      C.Symbols[At[Lengths[S]]++] = static_cast<uint16_t>(S);
  return true;
}

bool Inflater::block(const Codes &Lit, const Codes &Dist) {
  static const uint16_t LenBase[] = {
      3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
      31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
  static const uint8_t LenBits[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                    2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
  static const uint16_t DistBase[] = {
      1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
      33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
      1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
  while (true) {
    int S = symbol(Lit);
    if (S < 0)
      return false;
    if (S < 256) {
      Out += static_cast<char>(S);
      continue;
    }
    if (S == 256)
      return true;
    S -= 257;
    if (S >= 29)
      return false;
    size_t Len = LenBase[S] + take(LenBits[S]);
    int D = symbol(Dist);
    if (D < 0 || D >= 30)
      return false;
    size_t Back = DistBase[D] + take(D < 4 ? 0 : D / 2 - 1);
    if (Bad || Back > Out.size())
      return false;
    size_t From = Out.size() - Back;
    for (size_t I = 0; I < Len; ++I)
      Out += Out[From + I];
  }
}

bool Inflater::dynamic() {
  static const uint8_t Order[] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                  11, 4,  12, 3, 13, 2, 14, 1, 15};
  unsigned NLit = take(5) + 257, NDist = take(5) + 1, NCode = take(4) + 4;
  if (Bad || NLit > 286 || NDist > 30)
    return false;
  std::array<uint8_t, 320> L = {};
  for (unsigned I = 0; I < NCode; ++I)
    L[Order[I]] = static_cast<uint8_t>(take(3));
  Codes C;
  if (Bad || !make(C, ArrayRef(L).take_front(19)))
    return false;
  L = {};
  for (unsigned I = 0; I < NLit + NDist;) {
    int S = symbol(C);
    if (S < 0)
      return false;
    if (S < 16) {
      L[I++] = static_cast<uint8_t>(S);
      continue;
    }
    if (S == 16 && !I)
      return false;
    uint8_t V = S == 16 ? L[I - 1] : 0;
    unsigned N = S == 16 ? 3 + take(2) : S == 17 ? 3 + take(3) : 11 + take(7);
    if (Bad || I + N > NLit + NDist)
      return false;
    while (N--)
      L[I++] = V;
  }
  Codes Lit, Dist;
  return L[256] && make(Lit, ArrayRef(L).take_front(NLit)) &&
         make(Dist, ArrayRef(L).slice(NLit, NDist)) && block(Lit, Dist);
}

bool Inflater::run() {
  for (bool Last = false; !Last;) {
    Last = take(1);
    unsigned Type = take(2);
    if (Bad)
      return false;
    if (Type == 0) {
      // Stored; it starts at a byte.
      Bits = 0;
      Have = 0;
      if (Pos + 4 > In.size())
        return false;
      auto Two = [&](size_t P) {
        return static_cast<unsigned char>(In[P]) |
               static_cast<unsigned char>(In[P + 1]) << 8;
      };
      size_t N = Two(Pos);
      if ((N ^ 0xffff) != size_t(Two(Pos + 2)) || Pos + 4 + N > In.size())
        return false;
      Out += In.substr(Pos + 4, N);
      Pos += 4 + N;
    } else if (Type == 1) {
      std::array<uint8_t, 288> L;
      for (size_t I = 0; I < L.size(); ++I)
        L[I] = I < 144 ? 8 : I < 256 ? 9 : I < 280 ? 7 : 8;
      std::array<uint8_t, 30> D;
      D.fill(5);
      Codes Lit, Dist;
      if (!make(Lit, L) || !make(Dist, D) || !block(Lit, Dist))
        return false;
    } else if (Type != 2 || !dynamic()) {
      return false;
    }
  }
  return true;
}

bool gzipExpand(StringRef In, std::string &Out, std::string *Err) {
  bool First = true;
  auto Fail = [&](const char *M) {
    *Err = M;
    return false;
  };
  auto LE = [&](size_t P) {
    uint32_t V = 0;
    for (unsigned I = 4; I--;)
      V = V << 8 | static_cast<unsigned char>(In[P + I]);
    return V;
  };
  while (!In.empty()) {
    if (In.size() < 18 || !In.starts_with("\x1f\x8b\x08")) {
      // Zeros may fill up the last block of a tape.
      if (!First && In.find_first_not_of('\0') == StringRef::npos)
        return true;
      return Fail("not in gzip format");
    }
    First = false;
    unsigned Flags = static_cast<unsigned char>(In[3]);
    size_t P = 10;
    if (Flags & 4)
      P += 2 + (static_cast<unsigned char>(In[10]) |
                static_cast<unsigned char>(In[11]) << 8);
    for (unsigned Name : {8u, 16u})
      if (Flags & Name) {
        P = In.find('\0', P);
        if (P == StringRef::npos)
          return Fail("unexpected end of file");
        ++P;
      }
    if (Flags & 2)
      P += 2;
    if (P >= In.size())
      return Fail("unexpected end of file");
    size_t Start = Out.size();
    Inflater I(In.substr(P), Out);
    if (!I.run())
      return Fail("invalid compressed data");
    P += I.used();
    if (P + 8 > In.size())
      return Fail("unexpected end of file");
    StringRef Made = StringRef(Out).substr(Start);
    if (llvm::crc32(arrayRefFromStringRef(Made)) != LE(P))
      return Fail("invalid compressed data: crc error");
    if (static_cast<uint32_t>(Made.size()) != LE(P + 4))
      return Fail("invalid compressed data: length error");
    In = In.substr(P + 8);
  }
  return !First || Fail("unexpected end of file");
}

int doGzip(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "cdfknqtv123456789",
               {{"stdout", 'c'},
                {"to-stdout", 'c'},
                {"decompress", 'd'},
                {"uncompress", 'd'},
                {"force", 'f'},
                {"keep", 'k'},
                {"no-name", 'n'},
                {"quiet", 'q'},
                {"test", 't'},
                {"best", '9'},
                {"fast", '1'}}))
    return 1;
  bool Zcat = O.Name == "zcat";
  bool Expand = O.has('d') || O.has('t') || O.Name == "gunzip" || Zcat;
  if (O.has('v'))
    return S.fail(O.Name, "unsupported option -- 'v'");
  int Level = 6;
  for (const auto &F : O.Found)
    if (isDigit(F.first))
      Level = F.first - '0';
  Strings Files = O.Rest;
  if (Files.empty())
    Files.push_back("-");
  int RC = 0;
  for (std::string F : Files) {
    std::string In, Err, Out;
    bool Stdout = F == "-" || O.has('c') || Zcat || O.has('t');
    if (Expand && F != "-" && !StringRef(F).ends_with(".gz") &&
        !fileExists(S.path(F), true))
      F += ".gz";
    fs::file_status St;
    if (!Stdout && !fs::status(S.path(F), St) && (St.permissions() & 06000)) {
      RC = S.fail(O.Name, F + ": runs as its owner or group; ignored", 2);
      continue;
    }
    // The other names of the file would not be compressed.
    if (!Stdout && !O.has('f') && !fs::status(S.path(F), St, false)) {
      if (isLink(S.path(F))) {
        RC = S.fail(O.Name, F + ": is a link; ignored");
        continue;
      }
      if (St.type() == fs::file_type::regular_file && St.getLinkCount() > 1) {
        RC = S.fail(O.Name, F + ": has other links; ignored", 2);
        continue;
      }
    }
    if (!slurp(S, F, In, &Err)) {
      RC = Err == "Is a directory"
               ? S.fail(O.Name, F + " is a directory -- ignored", 2)
               : S.fail(O.Name, F + ": " + Err);
      continue;
    }
    std::string To;
    if (Expand) {
      if (!Stdout) {
        StringRef T = F;
        if (T.consume_back(".tgz"))
          To = (T + ".tar").str();
        else if (T.consume_back(".gz"))
          To = T.str();
        else {
          RC = S.fail(O.Name, F + ": unknown suffix -- ignored", 2);
          continue;
        }
      }
      if (!gzipExpand(In, Out, &Err)) {
        RC = S.fail(O.Name, F + ": " + Err);
        continue;
      }
    } else {
      Out = gzipCompress(In, Level);
      To = F + ".gz";
    }
    if (O.has('t'))
      continue;
    if (Stdout) {
      S.out(Out);
      continue;
    }
    std::string PT = S.path(To);
    if (fileExists(PT) && !O.has('f')) {
      RC = S.fail(O.Name, To + " already exists", 2);
      continue;
    }
    // Another name until all is there: what has this one, which may be a link
    // to the input, is replaced and not written to.
    std::error_code EC;
    std::string Tmp;
    FileRef W = openTemporary(PT, Tmp, &Err, S.Umask);
    if (W && writeFD(W->fd(), Out, &EC)) {
      W.reset();
      if (!fs::status(S.path(F), St)) {
        keepOwner(Tmp, St);
        keepMode(S.path(F), -1, Tmp, St.permissions() & 0777);
        setFileTimes(Tmp, St.getLastAccessedTime(),
                     St.getLastModificationTime());
      }
      EC = replaceEntry(Tmp, PT);
    } else if (!W) {
      RC = S.fail(O.Name, To + ": " + Err);
      continue;
    }
    if (EC) {
      W.reset();
      removeEntry(Tmp);
      sys::DontRemoveFileOnSignal(Tmp);
      RC = S.fail(O.Name, To + ": " + EC.message());
      continue;
    }
    if (!O.has('k'))
      removeEntry(S.path(F));
  }
  return RC;
}

//===----------------------------------------------------------------------===//
// tar
//===----------------------------------------------------------------------===//

namespace {
class Tar {
public:
  explicit Tar(ShellState &S) : S(S) {}
  int run(const Strings &Args);

private:
  ShellState &S;
  FileRef F;             // the archive
  bool InMemory = false; // its data is (or goes) here, because of gzip
  std::string Data;
  size_t DataPos = 0;
  int RC = 0;

  // Options.
  char Mode = 0;
  std::string File, Dir;
  Strings Exclude, Names;
  std::vector<std::pair<std::string, std::string>> Work; // directory, name
  bool Follow = false, Verbose = false, Absolute = false, ToStdout = false,
       Touch = false, KeepOld = false, SkipOld = false, NoRecursion = false,
       Wildcards = false, Ustar = false, NumericOwner = false;
  int SameMode = -1, SameOwner = -1;
  unsigned Strip = 0;
  enum { Plain, Gzip, Other } Compression = Plain;
  bool AutoCompress = false;
  std::optional<unsigned> Owner, Group;
  std::string OwnerName, GroupName;
  std::optional<sys::TimePoint<>> Time;
  std::map<fs::UniqueID, std::string> Linked;
  DirectoryChain Above;
  std::optional<fs::UniqueID> Archive; // which file F is

  void noteArchive() {
    fs::file_status St;
    if (!fs::status(F->fd(), St) && St.type() == fs::file_type::regular_file)
      Archive = St.getUniqueID();
  }
  bool isArchive(const fs::file_status &St) const {
    return Archive && *Archive == St.getUniqueID();
  }
  /// -C: what follows is there.
  bool enter(StringRef D) {
    Dir = joinPath(Dir, D);
    if (fs::is_directory(Dir))
      return true;
    fail(D + (fileExists(Dir) ? ": Not a directory"
                              : ": No such file or directory"));
    return false;
  }
  int fail(const Twine &M) { return RC = S.fail("tar", M.str(), 2); }
  bool parse(const Strings &Args);
  bool letters(StringRef Flags, bool Old, const Strings &Args, size_t &I);
  bool longOption(StringRef A, const Strings &Args, size_t &I);
  bool lines(const std::string &Name, Strings &L);
  bool owner(StringRef V, std::optional<unsigned> &Id, std::string &Name);
  int external(const Strings &Args);

  bool excluded(StringRef Name) const;

  // Writing.
  void put(StringRef D);
  uint64_t Passed = 0;                      // the bytes of the archive so far
  static constexpr unsigned Record = 10240; // what it is a multiple of
  void data(StringRef D) {
    put(D);
    if (size_t R = D.size() % 512)
      put(std::string(512 - R, '\0'));
  }
  void header(StringRef Name, char Type, unsigned Perm, uint64_t Size,
              int64_t When, StringRef Link, const fs::file_status *St);
  void add(const std::string &Dir, const std::string &Name);
  int create();

  // Reading.
  bool get(char *P, size_t N);
  int extract();

  struct Member {
    std::string Name, Link;
    char Type = '0';
    uint64_t Size = 0;
    int64_t When = 0;
    unsigned Perm = 0, User = 0, Group = 0;
    std::string UserName, GroupName;
  };
  struct PendingLink {
    std::string Path, To;
    bool Hard, Safe;
  };
  /// With Now, only if nothing that comes later can change how it is made.
  bool makeLink(const PendingLink &L, bool Now);
  /// False if a link leads from the directory of P to one that is not in Dir.
  bool isBelow(StringRef P);
  std::set<std::string> Below; // directories known to be there
  void finish(const std::string &P, const Member &M, bool Link);
  std::string describe(const Member &M);
};
} // namespace

bool Tar::excluded(StringRef Name) const {
  Name = Name.rtrim('/');
  for (const std::string &P : Exclude) {
    // A pattern stands for a part of a name, from any '/' to any other: what
    // is below an excluded directory is excluded too.
    StringRef N = Name;
    while (true) {
      for (size_t E = N.find('/', 1);; E = N.find('/', E + 1)) {
        if (globMatch(P, N.take_front(E)))
          return true;
        if (E == StringRef::npos)
          break;
      }
      size_t I = N.find('/');
      if (I == StringRef::npos)
        break;
      N = N.substr(I + 1);
    }
  }
  return false;
}

//===--- Writing ----------------------------------------------------------===//

void Tar::put(StringRef D) {
  Passed += D.size();
  if (InMemory) {
    Data += D;
    return;
  }
  std::error_code EC;
  if (F && !writeFD(F->fd(), D, &EC)) {
    F.reset();
    fail("cannot write the archive: " + EC.message());
  }
}

/// A number in octal, or in base 256 if that has too few digits.
static void number(char *P, size_t N, uint64_t V) {
  if (V >> (3 * (N - 1))) {
    for (size_t I = N - 1; I > 0; --I, V >>= 8)
      P[I] = static_cast<char>(V & 0xff);
    P[0] = static_cast<char>(0x80);
    return;
  }
  for (size_t I = N - 1; I-- > 0; V >>= 3)
    P[I] = static_cast<char>('0' + (V & 7));
  P[N - 1] = 0;
}

static unsigned checksum(const char *H) {
  unsigned Sum = 0;
  for (size_t I = 0; I < 512; ++I)
    Sum += I >= 148 && I < 156 ? ' ' : static_cast<unsigned char>(H[I]);
  return Sum;
}

void Tar::header(StringRef Name, char Type, unsigned Perm, uint64_t Size,
                 int64_t When, StringRef Link, const fs::file_status *St) {
  StringRef Prefix;
  if (Name.size() > 100 && Ustar) {
    // The name in two parts.
    size_t I = Name.rfind('/', std::min<size_t>(Name.size() - 1, 156));
    if (I == StringRef::npos || !I || Name.size() - I - 1 > 100) {
      fail(Name + ": file name is too long for this format; not dumped");
      return;
    }
    Prefix = Name.take_front(I);
    Name = Name.substr(I + 1);
  } else if (Name.size() > 100) {
    // The long names of GNU tar.
    std::string Body = Name.str() + std::string(1, '\0');
    header("././@LongLink", 'L', 0644, Body.size(), 0, "", nullptr);
    data(Body);
  }
  if (Link.size() > 100) {
    if (Ustar) {
      fail(Name + ": link name is too long for this format; not dumped");
      return;
    }
    std::string Body = Link.str() + std::string(1, '\0');
    header("././@LongLink", 'K', 0644, Body.size(), 0, "", nullptr);
    data(Body);
  }
  char H[512] = {};
  memcpy(H, Name.data(), std::min<size_t>(Name.size(), 100));
  number(H + 100, 8, Perm);
  unsigned U = 0, G = 0;
  std::string UN, GN;
  if (St) {
#ifndef _WIN32
    U = St->getUser();
    G = St->getGroup();
    if (const passwd *E = ::getpwuid(U))
      UN = E->pw_name;
    if (const group *E = ::getgrgid(G))
      GN = E->gr_name;
#endif
    if (Owner) {
      U = *Owner;
      UN = OwnerName;
    }
    if (Group) {
      G = *Group;
      GN = GroupName;
    }
    if (NumericOwner)
      UN = GN = "";
  }
  number(H + 108, 8, U);
  number(H + 116, 8, G);
  number(H + 124, 12, Size);
  number(H + 136, 12, When < 0 ? 0 : When);
  H[156] = Type;
  llvm::copy(Link.take_front(100), H + 157);
  memcpy(H + 257, "ustar\00000", 8);
  llvm::copy(StringRef(UN).take_front(31), H + 265);
  llvm::copy(StringRef(GN).take_front(31), H + 297);
  llvm::copy(Prefix, H + 345);
  number(H + 148, 7, checksum(H));
  H[155] = ' ';
  put(StringRef(H, 512));
}

void Tar::add(const std::string &Base, const std::string &Name) {
  if (excluded(Name) || (RC && !F && !InMemory))
    return;
  std::string P = joinPath(Base, Name);
  fs::file_status St;
  bool Link = !Follow && isLink(P);
  if (std::error_code EC = fs::status(P, St, !Link)) {
    fail(Name + ": Cannot stat: " + EC.message());
    return;
  }
  StringRef Member = Name;
  if (!Absolute) {
    // What leads out of the directory is not stored.
    size_t Up = StringRef("/" + Name + "/").rfind("/../");
    if (Up != StringRef::npos)
      Member = Member.substr(std::min(Up + 3, Member.size()));
    Member = Member.ltrim('/');
    if (Member.empty())
      Member = "./";
  }
  if (Verbose)
    (File == "-" ? S.err(Name + "\n") : S.out(Name + "\n"));
  int64_t T = sys::toTimeT(Time ? *Time : St.getLastModificationTime());
  unsigned Perm = St.permissions() & 07777;
  if (Link) {
    std::string L;
    if (std::error_code EC = readLink(P, L))
      fail(Name + ": Cannot readlink: " + EC.message());
    else
      header(Member, '2', 0777, 0, T, L, &St);
    return;
  }
  if (St.type() == fs::file_type::directory_file) {
    if (NoRecursion || Link) {
      header((Member.rtrim('/') + "/").str(), '5', Perm, 0, T, "", &St);
      return;
    }
    if (!Above.enter(P)) {
      fail(Name + ": recursive directory loop; not dumped");
      return;
    }
    llvm::scope_exit Leave([&] { Above.leave(); });
    header((Member.rtrim('/') + "/").str(), '5', Perm, 0, T, "", &St);
    Strings Kids;
    if (std::error_code EC = listDirectory(P, Kids))
      fail(Name + ": Cannot open: " + EC.message());
    for (const std::string &K : Kids)
      add(Base, StringRef(Name).ends_with("/") ? Name + K : Name + "/" + K);
    return;
  }
  if (St.type() != fs::file_type::regular_file) {
    fail(Name + ": unsupported kind of file; not dumped");
    return;
  }
  // Half of it would be in there, and extracting that would destroy it.
  if (isArchive(St)) {
    S.err("tar: " + Name + ": this is the archive itself; left out\n");
    return;
  }
  if (St.getLinkCount() > 1) {
    std::string &First = Linked[St.getUniqueID()];
    if (!First.empty()) {
      header(Member, '1', Perm, 0, T, First, &St);
      return;
    }
    First = Member.str();
  }
  std::string Err;
  FileRef In = openFile(P, OpenMode::Read, &Err);
  if (!In) {
    fail(Name + ": Cannot open: " + Err);
    return;
  }
  uint64_t Left = St.getSize();
  header(Member, '0', Perm, Left, T, "", &St);
  std::vector<char> Buf(1 << 16);
  while (Left) {
    long N = readFD(In->fd(), Buf.data(), std::min<uint64_t>(Left, Buf.size()));
    if (N <= 0) {
      // It got shorter meanwhile.
      fail(Name + ": File shrank; padding with zeros");
      for (; Left; Left -= std::min<uint64_t>(Left, 512))
        put(std::string(std::min<uint64_t>(Left, 512), '\0'));
      break;
    }
    put(StringRef(Buf.data(), N));
    Left -= N;
  }
  if (size_t R = St.getSize() % 512)
    put(std::string(512 - R, '\0'));
}

int Tar::create() {
  if (Work.empty())
    return fail("Cowardly refusing to create an empty archive");
  std::string Err;
  F = File == "-" ? fdOf(S, 1)
                  : openFile(S.path(File), OpenMode::Write, &Err, S.Umask);
  if (!F)
    return fail(File + ": Cannot open: " + Err);
  noteArchive();
  InMemory = Compression == Gzip;
  for (const auto &W : Work)
    add(W.first, W.second);
  put(std::string(alignTo(Passed + 1024, Record) - Passed, '\0'));
  if (InMemory) {
    InMemory = false;
    put(gzipCompress(Data, 6));
  }
  return RC;
}

//===--- Reading ----------------------------------------------------------===//

bool Tar::get(char *P, size_t N) {
  if (InMemory) {
    if (Data.size() - DataPos < N)
      return false;
    memcpy(P, Data.data() + DataPos, N);
    DataPos += N;
    return true;
  }
  size_t Got = std::min(N, Data.size() - DataPos); // read ahead
  memcpy(P, Data.data() + DataPos, Got);
  DataPos += Got;
  while (Got < N) {
    long R = readFD(F->fd(), P + Got, N - Got);
    if (R <= 0)
      return false;
    Got += R;
    Passed += R;
  }
  return true;
}

bool Tar::isBelow(StringRef P) {
  std::string Up = sys::path::parent_path(P).str(), Top, Real;
  if (P == Dir || Up == Dir || Below.count(Up))
    return true;
  if (realPath(Dir, MissingParts::Any, Top) ||
      realPath(Up, MissingParts::Any, Real))
    return false;
  if (Real != Top && !StringRef(Top).ends_with("/"))
    Top += "/";
  if (Real != Top && !StringRef(Real).starts_with(Top))
    return false;
  Below.insert(Up);
  return true;
}

bool Tar::makeLink(const PendingLink &L, bool Now) {
  Below.clear();
  std::error_code EC;
  if (L.Hard) {
    EC = fs::create_hard_link(L.To, L.Path);
  } else {
    std::string Behind = joinPath(sys::path::parent_path(L.Path), L.To);
#ifdef _WIN32
    // A link to a directory is of another kind.
    if (Now && !fileExists(Behind, true))
      return false;
#endif
    EC = makeSymbolicLink(L.To, L.Path);
    if (isLinkRefused(EC)) {
      // A copy of what is complete, but of nothing outside of the directory.
      if (Now)
        return false;
      if (!L.Safe || !fileExists(Behind, true)) {
        fail(L.Path + ": Cannot link to " + L.To + ": " +
             (L.Safe ? NoLinkHere : EC.message()));
        return true;
      }
      if (!copyForLink(S, "tar", Behind, L.Path))
        RC = std::max(RC, 2);
      return true;
    }
  }
  if (EC)
    fail(L.Path + ": Cannot link to " + L.To + ": " + EC.message());
  return true;
}

void Tar::finish(const std::string &P, const Member &M, bool Link) {
#ifndef _WIN32
  if (SameOwner) {
    unsigned U = M.User, G = M.Group;
    if (!NumericOwner) {
      if (const passwd *E =
              M.UserName.empty() ? nullptr : ::getpwnam(M.UserName.c_str()))
        U = E->pw_uid;
      if (const group *E =
              M.GroupName.empty() ? nullptr : ::getgrnam(M.GroupName.c_str()))
        G = E->gr_gid;
    }
    if (::lchown(P.c_str(), U, G))
      fail(M.Name + ": Cannot change ownership: " +
           std::error_code(errno, std::generic_category()).message());
  }
#endif
  if (Link)
    return;
  unsigned Perm = SameMode ? M.Perm : M.Perm & 0777 & ~S.Umask;
  if (std::error_code EC = fs::setPermissions(P, static_cast<fs::perms>(Perm)))
    fail(M.Name + ": Cannot change mode: " + EC.message());
  if (!Touch) {
    sys::TimePoint<> T = sys::toTimePoint(static_cast<std::time_t>(M.When));
    if (std::error_code EC = setFileTimes(P, T, T))
      fail(M.Name + ": Cannot utime: " + EC.message());
  }
}

/// The line for "tar tv".
std::string Tar::describe(const Member &M) {
  std::string R(1, M.Type == '5'   ? 'd'
                   : M.Type == '2' ? 'l'
                   : M.Type == '1' ? 'h'
                                   : '-');
  for (int B = 8; B >= 0; --B)
    R += (M.Perm >> B) & 1 ? "xwr"[B % 3] : '-';
  std::string Who =
      (NumericOwner || M.UserName.empty() ? std::to_string(M.User)
                                          : M.UserName) +
      "/" +
      (NumericOwner || M.GroupName.empty() ? std::to_string(M.Group)
                                           : M.GroupName);
  std::string Size = std::to_string(M.Size);
  size_t Width = 19;
  if (Who.size() + Size.size() < Width)
    Size.insert(0, Width - Who.size() - Size.size(), ' ');
  ZonedTime Z;
  auto T = sys::toTimePoint(static_cast<std::time_t>(M.When));
  if (!zonedTime(T, S.get("TZ"), false, Z))
    zonedTime(T, nullptr, true, Z);
  R += " " + Who + " " + Size + " " + formatTime("%Y-%m-%d %H:%M", Z) + " " +
       M.Name;
  if (M.Type == '2')
    R += " -> " + M.Link;
  else if (M.Type == '1')
    R += " link to " + M.Link;
  return R;
}

int Tar::extract() {
  bool List = Mode == 't';
  std::string Err;
  F = File == "-" ? fdOf(S, 0) : openFile(S.path(File), OpenMode::Read, &Err);
  if (!F)
    return fail(File + ": Cannot open: " + Err);
  noteArchive();
  // What compression there is shows in the first bytes.
  char H[512];
  size_t Got = 0;
  for (long N; Got < 6 && (N = readFD(F->fd(), H + Got, 512 - Got)) > 0;)
    Got += N;
  Data.assign(H, Got);
  Passed = Got;
  if (StringRef(Data).starts_with("\x1f\x8b")) {
    std::string Packed = std::move(Data);
    std::vector<char> Buf(1 << 16);
    for (long N; (N = readFD(F->fd(), Buf.data(), Buf.size())) > 0;)
      Packed.append(Buf.data(), N);
    Data.clear();
    if (!gzipExpand(Packed, Data, &Err))
      return fail(File + ": " + Err);
    InMemory = true;
  } else if (Compression == Gzip) {
    return fail(File + ": not in gzip format");
  } else if (Got == 0) {
    return fail("This does not look like a tar archive");
  }

  // Links that may lead out of the directory are made when all else is done,
  // so that no member goes through them.  Directories get their permissions
  // and times at the end, since other members go into them.
  SmallVector<PendingLink, 0> Links;
  std::vector<std::pair<std::string, Member>> Dirs;
  std::map<std::string, std::string> Global;
  std::string LongName, LongLink;
  std::map<std::string, std::string> Pax;
  std::vector<bool> Seen(Names.size());
  bool Any = false;
  while (true) {
    if (!get(H, 512)) {
      if (!Any)
        return fail("This does not look like a tar archive");
      break; // some archives lack the blocks of zeros
    }
    if (llvm::all_of(H, [](char C) { return C == 0; }))
      break;
    auto Number = [&](size_t O, size_t N) {
      uint64_t V = 0;
      if (static_cast<unsigned char>(H[O]) & 0x80) {
        for (size_t I = O; I < O + N; ++I)
          V = V << 8 |
              (static_cast<unsigned char>(H[I]) & (I == O ? 0x7f : 0xff));
        return V;
      }
      size_t I = O;
      while (I < O + N && H[I] == ' ')
        ++I;
      for (; I < O + N && H[I] >= '0' && H[I] <= '7'; ++I)
        V = V * 8 + (H[I] - '0');
      return V;
    };
    auto Text = [&](size_t O, size_t N) {
      return std::string(H + O, strnlen(H + O, N));
    };
    if (Number(148, 8) != checksum(H))
      return fail(Any ? "Damaged header in the archive"
                      : "This does not look like a tar archive");
    Any = true;
    Member M;
    M.Name = Text(0, 100);
    if (memcmp(H + 257, "ustar\0", 6) == 0 && H[345])
      M.Name = Text(345, 155) + "/" + M.Name;
    M.Link = Text(157, 100);
    M.Type = H[156] ? H[156] : '0';
    M.Size = Number(124, 12);
    M.When = static_cast<int64_t>(Number(136, 12));
    M.Perm = Number(100, 8) & 07777;
    M.User = static_cast<unsigned>(Number(108, 8));
    M.Group = static_cast<unsigned>(Number(116, 8));
    if (memcmp(H + 257, "ustar", 5) == 0) {
      M.UserName = Text(265, 32);
      M.GroupName = Text(297, 32);
    }
    // Records that say something about the next member.
    if (StringRef("LKxg").contains(M.Type)) {
      if (M.Size > (1 << 26))
        return fail("Damaged header in the archive");
      std::string B((M.Size + 511) / 512 * 512, 0);
      if (!get(B.data(), B.size()))
        return fail("Unexpected EOF in archive");
      if (M.Type == 'L' || M.Type == 'K') {
        (M.Type == 'L' ? LongName : LongLink) = B.c_str();
        continue;
      }
      // "LENGTH KEY=VALUE\n"
      for (StringRef R = StringRef(B).take_front(M.Size); !R.empty();) {
        size_t N;
        StringRef Q = R;
        if (Q.consumeInteger(10, N) || N > R.size() ||
            N < R.size() - Q.size() + 2)
          return fail("Damaged extended header in the archive");
        StringRef Entry = R.take_front(N).drop_front(R.size() - Q.size());
        Entry.consume_front(" ");
        Entry.consume_back("\n");
        auto [K, V] = Entry.split('=');
        (M.Type == 'x' ? Pax : Global)[K.str()] = V.str();
        R = R.drop_front(N);
      }
      continue;
    }
    auto Values = Global;
    for (auto &V : Pax)
      Values[V.first] = V.second;
    Pax.clear();
    for (const auto &V : Values) {
      StringRef X = V.second;
      if (V.first == "path")
        M.Name = V.second;
      else if (V.first == "linkpath")
        M.Link = V.second;
      else if (V.first == "size")
        X.getAsInteger(10, M.Size);
      else if (V.first == "mtime")
        X.split('.').first.getAsInteger(10, M.When);
      else if (V.first == "uid")
        X.getAsInteger(10, M.User);
      else if (V.first == "gid")
        X.getAsInteger(10, M.Group);
      else if (V.first == "uname")
        M.UserName = V.second;
      else if (V.first == "gname")
        M.GroupName = V.second;
      else if (StringRef(V.first).starts_with("GNU.sparse"))
        return fail(M.Name + ": unsupported sparse file");
    }
    if (!LongName.empty())
      M.Name = std::exchange(LongName, "");
    if (!LongLink.empty())
      M.Link = std::exchange(LongLink, "");
    // Old archives mark a directory only with a '/' at the end.
    if ((M.Type == '0' || M.Type == '7') && StringRef(M.Name).ends_with("/"))
      M.Type = '5';
    if (M.Type == '7')
      M.Type = '0';
    if (StringRef("123456").contains(M.Type))
      M.Size = 0;

    bool Want = Names.empty();
    for (size_t I = 0; I < Names.size(); ++I) {
      StringRef N = StringRef(Names[I]).rtrim('/'), Have = M.Name;
      bool Hit = Wildcards ? globMatch(N, Have.rtrim('/'))
                           : Have.rtrim('/') == N ||
                                 (Have.starts_with(N) &&
                                  Have.substr(N.size()).starts_with("/"));
      if (Hit)
        Seen[I] = Want = true;
    }
    Want &= !excluded(M.Name);
    if (Want && (List || Verbose)) {
      std::string L = (List && Verbose ? describe(M) : M.Name) + "\n";
      ToStdout ? S.err(L) : S.out(L);
    }
    FileRef Out;
    std::string P;
    bool Unknown = !StringRef("0125").contains(M.Type);
    if (Want && !List && Unknown) {
      fail(M.Name + ": unsupported kind of member '" + Twine(M.Type) + "'");
      Want = false;
    }
    if (Want && !List && ToStdout) {
      Out = M.Type == '0' ? fdOf(S, 1) : nullptr;
    } else if (Want && !List) {
      // Members stay below the directory.
      std::string Name = M.Name, Link = M.Link;
      auto Cut = [&](std::string &N) {
        for (unsigned I = 0; I < Strip; ++I) {
          size_t E = N.find('/');
          N = E == std::string::npos ? ""
                                     : StringRef(N).substr(E).ltrim('/').str();
        }
      };
      Cut(Name);
      if (M.Type == '1')
        Cut(Link);
      StringRef Rel = Absolute ? StringRef(Name) : StringRef(Name).ltrim('/');
      std::string C = cleanPath(Rel);
      if (Name.empty() || (Strip && Rel.empty())) {
        Want = false;
      } else if (!Absolute && (C == ".." || StringRef(C).starts_with("../") ||
                               isAbsolute(C))) {
        fail(M.Name + ": Member name leaves the directory");
        Want = false;
      } else {
        P = joinPath(Dir, C);
        bool Through = false;
        llvm::erase_if(Links, [&](const PendingLink &L) {
          Through |= StringRef(P).starts_with(L.Path + "/");
          return L.Path == P; // replaced by this member
        });
        std::string To = cleanPath(StringRef(Link).ltrim('/'));
        bool Leaves = To == ".." || StringRef(To).starts_with("../");
        if (Through) {
          fail(M.Name + ": Cannot open: Not a directory");
        } else if (!Absolute && !isBelow(P)) {
          fail(M.Name + ": Cannot open: a link leads out of the directory");
        } else if (M.Type == '5') {
          // It replaces a file, and also a link to a directory, through which
          // the members would go somewhere else.
          std::error_code EC;
          if (!KeepOld && C != "." && fileExists(P) && !isRealDirectory(P))
            EC = removeEntry(P);
          if (!EC)
            EC = makeDirectory(P, true, S.Umask & ~0700, true);
          if (EC)
            fail(M.Name + ": Cannot mkdir: " + EC.message());
          else
            Dirs.push_back({P, M});
        } else if (M.Type == '1' && !Absolute &&
                   (Leaves || !isBelow(joinPath(Dir, To)))) {
          fail(M.Name + ": Link leaves the directory");
        } else if (M.Type == '1' && fileExists(P) &&
                   joinPath(Dir, Absolute ? Link : To) == P) {
          // The member is there already: a file named twice links to itself.
        } else if (fs::file_status Old;
                   !isLink(P) && !fs::status(P, Old) && isArchive(Old)) {
          fail(M.Name + ": Cannot open: this is the archive being read");
        } else if (KeepOld && fileExists(P)) {
          if (!SkipOld)
            fail(M.Name + ": Cannot open: File exists");
        } else {
          makeDirectory(sys::path::parent_path(P).str(), true, S.Umask, true);
          std::error_code EC;
          if (fileExists(P))
            EC = removeEntry(P);
          if (EC) {
            fail(M.Name + ": Cannot open: " + EC.message());
          } else if (M.Type == '2') {
            bool Safe =
                Absolute || !(isAbsolute(Link) ||
                              is_contained(llvm::split(Link, '/'), ".."));
            Links.push_back({P, Link, false, Safe});
            if (Safe && makeLink(Links.back(), true)) {
              Links.pop_back();
              if (isLink(P))
                finish(P, M, true);
            }
          } else if (M.Type == '1') {
            Links.push_back(
                {P, joinPath(Dir, Absolute ? Link : To), true, true});
            bool Later = llvm::any_of(Links, [&](const PendingLink &L) {
              return L.Path == Links.back().To;
            });
            if (!Later)
              makeLink(Links.pop_back_val(), false);
          } else {
            Out = openFile(P, OpenMode::Write, &Err, S.Umask);
            if (!Out)
              fail(M.Name + ": Cannot open: " + Err);
          }
        }
      }
    }
    uint64_t Left = (M.Size + 511) / 512 * 512, Rest = M.Size;
    std::vector<char> Buf(std::min<uint64_t>(Left, 1 << 16));
    while (Left) {
      size_t N = std::min<uint64_t>(Left, Buf.size());
      if (!get(Buf.data(), N))
        return fail("Unexpected EOF in archive");
      size_t D = std::min<uint64_t>(N, Rest);
      std::error_code EC;
      if (Out && !writeFD(Out->fd(), StringRef(Buf.data(), D), &EC)) {
        fail(M.Name + ": Cannot write: " + EC.message());
        Out.reset();
        P.clear();
      }
      Rest -= D;
      Left -= N;
    }
    if (Out && !ToStdout) {
      Out.reset();
      finish(P, M, false);
    }
  }
#ifdef _WIN32
  // First those that lead to something, which others may lead to.
  for (size_t Before = 0; Before != Links.size();) {
    Before = Links.size();
    llvm::erase_if(Links, [&](const PendingLink &L) {
      return !L.Hard &&
             fileExists(joinPath(sys::path::parent_path(L.Path), L.To), true) &&
             makeLink(L, false);
    });
  }
#endif
  for (const PendingLink &L : Links)
    makeLink(L, false);
  for (const auto &D : llvm::reverse(Dirs))
    // A later member may have put a link in its place.
    if (isRealDirectory(D.first))
      finish(D.first, D.second, false);
  for (size_t I = 0; I < Names.size(); ++I)
    if (!Seen[I])
      fail(Names[I] + ": Not found in archive");
  // Take the padding, so that the writer does not see a closed pipe; but what
  // comes after the last record is not for this.
  if (File == "-" && !InMemory)
    while (Passed % Record) {
      long N = readFD(F->fd(), H,
                      std::min<uint64_t>(sizeof(H), Record - Passed % Record));
      if (N <= 0)
        break;
      Passed += N;
    }
  return RC;
}

//===--- Options ----------------------------------------------------------===//

bool Tar::lines(const std::string &Name, Strings &L) {
  std::string T, Err;
  if (!slurp(S, Name, T, &Err)) {
    fail(Name + ": Cannot open: " + Err);
    return false;
  }
  StringRef R = T;
  while (!R.empty()) {
    auto [X, Tail] = R.split('\n');
    if (!X.trim("\r").empty())
      L.push_back(X.trim("\r").str());
    R = Tail;
  }
  return true;
}

/// NAME, NUMBER or NAME:NUMBER.
bool Tar::owner(StringRef V, std::optional<unsigned> &Id, std::string &Name) {
  auto [N, Num] = V.split(':');
  unsigned X = 0;
  if (V.contains(':')) {
    if (Num.getAsInteger(10, X)) {
      fail("invalid owner or group '" + V + "'");
      return false;
    }
    Name = N.str();
  } else if (V.getAsInteger(10, X)) {
    Name = V.str();
#ifndef _WIN32
    if (&Id == &Owner) {
      if (const passwd *E = ::getpwnam(Name.c_str()))
        X = E->pw_uid;
    } else if (const group *E = ::getgrnam(Name.c_str())) {
      X = E->gr_gid;
    }
#endif
  }
  Id = X;
  return true;
}

bool Tar::letters(StringRef Flags, bool Old, const Strings &Args, size_t &I) {
  for (size_t J = 0; J < Flags.size(); ++J) {
    char C = Flags[J];
    bool Ok = true;
    auto Value = [&]() -> std::string {
      if (!Old && J + 1 < Flags.size()) {
        std::string V = Flags.substr(J + 1).str();
        J = Flags.size();
        return V;
      }
      if (I < Args.size())
        return Args[I++];
      fail("option requires an argument -- '" + Twine(C) + "'");
      Ok = false;
      return "";
    };
    switch (C) {
    case 'c':
    case 'x':
    case 't':
      if (Mode && Mode != C) {
        fail("You may not specify more than one of '-ctx'");
        return false;
      }
      Mode = C;
      break;
    case 'f':
      File = Value();
      break;
    case 'v':
      Verbose = true;
      break;
    case 'h':
      Follow = true;
      break;
    case 'P':
      Absolute = true;
      break;
    case 'O':
      ToStdout = true;
      break;
    case 'm':
      Touch = true;
      break;
    case 'k':
      KeepOld = true;
      break;
    case 'p':
      SameMode = 1;
      break;
    case 'o':
      SameOwner = 0;
      break;
    case 'n':
    case 'B':
      break; // only how the archive is read
    case 'b':
      Value();
      break;
    case 'X':
      if (std::string V = Value(); Ok && !lines(V, Exclude))
        return false;
      break;
    case 'T': {
      Strings L;
      if (std::string V = Value(); Ok && !lines(V, L))
        return false;
      for (std::string &N : L)
        Work.push_back({Dir, std::move(N)});
      break;
    }
    case 'C':
      if (!enter(Value()))
        return false;
      break;
    case 'z':
      Compression = Gzip;
      break;
    case 'j':
    case 'J':
    case 'Z':
      Compression = Other;
      break;
    case 'a':
      AutoCompress = true;
      break;
    default:
      fail("unsupported option -- '" + Twine(C) + "'");
      return false;
    }
    if (!Ok)
      return false;
  }
  return true;
}

bool Tar::longOption(StringRef A, const Strings &Args, size_t &I) {
  auto [Name, V] = A.split('=');
  bool Given = A.contains('=');
  static const std::pair<const char *, char> Short[] = {
      {"create", 'c'},
      {"extract", 'x'},
      {"get", 'x'},
      {"list", 't'},
      {"verbose", 'v'},
      {"dereference", 'h'},
      {"absolute-names", 'P'},
      {"to-stdout", 'O'},
      {"touch", 'm'},
      {"keep-old-files", 'k'},
      {"gzip", 'z'},
      {"gunzip", 'z'},
      {"bzip2", 'j'},
      {"xz", 'J'},
      {"compress", 'Z'},
      {"auto-compress", 'a'},
      {"no-same-owner", 'o'},
      {"preserve-permissions", 'p'},
      {"same-permissions", 'p'}};
  for (const auto &X : Short)
    if (Name == X.first && !Given)
      return letters(StringRef(&X.second, 1), false, Args, I);
  if (Name == "zstd" || Name == "lzma" || Name == "lzip" ||
      Name == "use-compress-program") {
    Compression = Other;
    return true;
  }
  if (Name == "skip-old-files")
    return KeepOld = SkipOld = true;
  if (Name == "no-recursion")
    return NoRecursion = true;
  if (Name == "numeric-owner")
    return NumericOwner = true;
  if (Name == "wildcards")
    return Wildcards = true;
  if (Name == "no-wildcards") {
    Wildcards = false;
    return true;
  }
  if (Name == "same-owner") {
    SameOwner = 1;
    return true;
  }
  if (Name == "no-same-permissions") {
    SameMode = 0;
    return true;
  }
  // Files that exist are replaced in any case.
  if (Name == "overwrite" || Name == "unlink-first" || Name == "warning" ||
      Name == "no-auto-compress" || Name == "force-local")
    return true;
  static const char *const Valued[] = {
      "file",       "directory", "exclude",         "exclude-from",
      "files-from", "owner",     "group",           "mtime",
      "sort",       "format",    "strip-components"};
  if (!is_contained(Valued, Name)) {
    fail("unsupported option '--" + A + "'");
    return false;
  }
  std::string Value = V.str();
  if (!Given) {
    if (I >= Args.size()) {
      fail("option '--" + Name + "' requires an argument");
      return false;
    }
    Value = Args[I++];
  }
  if (Name == "file")
    File = Value;
  else if (Name == "directory")
    return enter(Value);
  else if (Name == "exclude")
    Exclude.push_back(Value);
  else if (Name == "exclude-from")
    return lines(Value, Exclude);
  else if (Name == "files-from") {
    Strings L;
    if (!lines(Value, L))
      return false;
    for (std::string &N : L)
      Work.push_back({Dir, std::move(N)});
  } else if (Name == "owner")
    return owner(Value, Owner, OwnerName);
  else if (Name == "group")
    return owner(Value, Group, GroupName);
  else if (Name == "mtime") {
    sys::TimePoint<> T;
    std::string Err;
    fs::file_status St;
    if (StringRef(Value).starts_with("/") ||
        StringRef(Value).starts_with(".")) {
      if (std::error_code EC = fs::status(S.path(Value), St)) {
        fail(Value + ": " + EC.message());
        return false;
      }
      T = St.getLastModificationTime();
    } else if (!parseDate(Value, S.get("TZ"), T, &Err)) {
      fail(Err);
      return false;
    }
    Time = T;
  } else if (Name == "sort") {
    // Directories are always read in the order of their names.
    if (Value != "name" && Value != "none") {
      fail("unsupported order '" + Value + "'");
      return false;
    }
  } else if (Name == "format") {
    Ustar = Value == "ustar";
    if (!Ustar && Value != "gnu" && Value != "oldgnu") {
      fail("unsupported format '" + Value + "'");
      return false;
    }
  } else if (StringRef(Value).getAsInteger(10, Strip)) {
    fail("invalid number of elements '" + Value + "'");
    return false;
  }
  return true;
}

bool Tar::parse(const Strings &Args) {
  size_t I = 1;
  // The first word may lack its dash (tar cfX file list): then the values
  // follow in the order of the letters.
  if (I < Args.size() && !Args[I].empty() && Args[I][0] != '-') {
    std::string A = Args[I++];
    if (!letters(A, true, Args, I))
      return false;
  }
  for (bool Options = true; I < Args.size();) {
    StringRef A = Args[I++];
    if (Options && A == "--") {
      Options = false;
    } else if (Options && A.consume_front("--")) {
      if (!longOption(A, Args, I))
        return false;
    } else if (Options && A.size() > 1 && A[0] == '-') {
      if (!letters(A.drop_front(), false, Args, I))
        return false;
    } else {
      Work.push_back({Dir, A.str()});
    }
  }
  if (!Mode) {
    fail("You must specify one of the -c, -x or -t options");
    return false;
  }
  if (Mode != 'c')
    for (const auto &W : Work)
      Names.push_back(W.second);
  if (File.empty()) {
    const std::string *T = S.get("TAPE");
    File = T ? *T : "-";
  }
  if (Mode == 'c' && AutoCompress) {
    StringRef E = StringRef(File).rsplit('.').second;
    Compression = E == "gz" || E == "tgz" || E == "taz" ? Gzip
                  : E == "tar" || E == File             ? Plain
                                                        : Other;
  }
  return true;
}

/// Other compression needs another program.
int Tar::external(const Strings &Args) {
  const std::string *Path = S.get("PATH");
  std::string P = findProgram("tar", Path ? *Path : "", S.Cwd);
  if (P.empty())
    return fail("this kind of compression needs a tar on the PATH");
  FileRef FDs[3] = {fdOf(S, 0), fdOf(S, 1), fdOf(S, 2)};
  std::string Err;
  int R =
      runProcess(P, Args, S.envStrings(), S.Cwd, FDs, &Err, S.Umask, &S.FDs);
  return R < 0 ? fail(Err) : R;
}

int Tar::run(const Strings &Args) {
  Dir = S.Cwd;
  if (!parse(Args))
    return 2;
  if (Compression != Other && Mode != 'c' && File != "-") {
    std::string Err;
    if (FileRef In = openFile(S.path(File), OpenMode::Read, &Err)) {
      char B[6] = {};
      long N = readFD(In->fd(), B, 6);
      StringRef M(B, std::max(N, 0L));
      if (M.starts_with("BZh") ||
          M.starts_with("\xfd"
                        "7zXZ") ||
          M.starts_with("\x28\xb5\x2f\xfd") || M.starts_with("LZIP"))
        Compression = Other;
    }
  }
  if (Compression == Other)
    return external(Args);
#ifndef _WIN32
  // Root restores all of it, as other tar programs do.
  bool Root = ::geteuid() == 0;
#else
  bool Root = false;
#endif
  if (SameMode < 0)
    SameMode = Root;
  if (SameOwner < 0)
    SameOwner = Root;
  return Mode == 'c' ? create() : extract();
}

int doTar(ShellState &S, const Strings &Args) { return Tar(S).run(Args); }

} // namespace gmake
