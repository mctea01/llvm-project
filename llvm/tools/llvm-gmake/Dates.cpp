//===- Dates.cpp - Time zones, formats and date ---------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Files.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/MemoryBuffer.h"
#include <ctime>
#include <mutex>

using namespace llvm;

namespace gmake {

/// Days from 1970-01-01 to a date of the Gregorian calendar.
static int64_t daysTo(int64_t Y, int M, int D) {
  Y -= M <= 2;
  int64_t Era = (Y >= 0 ? Y : Y - 399) / 400;
  int64_t InEra = Y - Era * 400;
  int64_t InYear = (153 * (M + (M > 2 ? -3 : 9)) + 2) / 5 + D - 1;
  return Era * 146097 + InEra * 365 + InEra / 4 - InEra / 100 + InYear - 719468;
}

/// mktime() for UTC.  The month may be out of range.
static std::time_t utcSeconds(const std::tm &TM) {
  int64_t Y = int64_t(TM.tm_year) + 1900 + TM.tm_mon / 12;
  int M = TM.tm_mon % 12;
  if (M < 0) {
    M += 12;
    --Y;
  }
  return static_cast<std::time_t>(
      (daysTo(Y, M + 1, 1) + TM.tm_mday - 1) * 86400 +
      int64_t(TM.tm_hour) * 3600 + int64_t(TM.tm_min) * 60 + TM.tm_sec);
}

static std::tm brokenDown(std::time_t T, bool Local) {
  std::tm TM = {};
#ifdef _WIN32
  Local ? ::localtime_s(&TM, &T) : ::gmtime_s(&TM, &T);
#else
  Local ? ::localtime_r(&T, &TM) : ::gmtime_r(&T, &TM);
#endif
  return TM;
}

namespace {
/// What is on the clocks of a place for a while.
struct ZoneType {
  long Offset = 0; // seconds east of UTC
  std::string Name;
};

/// A day of each year on which the clocks change.
struct ZoneChange {
  char Kind = 'M'; // "Mm.w.d", "Jn" or "n"
  int Month = 0, Week = 0, Day = 0;
  int64_t Time = 7200; // on the clocks as they were
};

/// A time zone, from the data of the system or from a rule as in POSIX.
struct TimeZone {
  std::vector<std::pair<int64_t, ZoneType>> Changes;
  ZoneType First;                  // before them
  ZoneType Standard, Summer;       // after them, by the rule
  std::optional<ZoneChange> Start; // of the summer time, if there is one
  ZoneChange End;
  bool HasRule = false;

  bool rule(StringRef V);
  bool load(StringRef Name);
  const ZoneType &at(int64_t T) const;
};

struct ZoneInfo {
  enum { Local, Given, Unknown } K = Local;
  std::shared_ptr<const TimeZone> Zone;
};
} // namespace

/// NAME[+-]hh[:mm[:ss]], where a zone west of UTC is positive.
static bool zoneName(StringRef &V, std::string &Name) {
  StringRef N;
  if (V.consume_front("<")) {
    size_t E = V.find('>');
    if (E == StringRef::npos)
      return false;
    N = V.take_front(E);
    V = V.substr(E + 1);
  } else {
    N = V.take_while(isAlpha);
    V = V.drop_front(N.size());
  }
  Name = N.str();
  return N.size() >= 3;
}

static bool zoneTime(StringRef &V, int64_t &Seconds) {
  bool Minus = V.consume_front("-");
  if (!Minus)
    V.consume_front("+");
  Seconds = 0;
  for (int64_t Unit : {3600, 60, 1}) {
    unsigned X = 0;
    if (Unit != 3600 && !V.consume_front(":"))
      break;
    if (V.consumeInteger(10, X) || X > (Unit == 3600 ? 167 : 59))
      return false;
    Seconds += X * Unit;
  }
  if (Minus)
    Seconds = -Seconds;
  return true;
}

/// STD offset [DST [offset] [, start [/time], end [/time]]]
bool TimeZone::rule(StringRef V) {
  int64_t X;
  if (!zoneName(V, Standard.Name) || !zoneTime(V, X))
    return false;
  Standard.Offset = static_cast<long>(-X);
  HasRule = true;
  if (V.empty())
    return true;
  if (!zoneName(V, Summer.Name))
    return false;
  Summer.Offset = Standard.Offset + 3600;
  if (!V.empty() && V[0] != ',') {
    if (!zoneTime(V, X))
      return false;
    Summer.Offset = static_cast<long>(-X);
  }
  if (V.empty())
    V = ",M3.2.0,M11.1.0";
  auto Change = [&](ZoneChange &C) {
    if (!V.consume_front(","))
      return false;
    C.Kind = V.consume_front("M") ? 'M' : V.consume_front("J") ? 'J' : 'n';
    if (C.Kind != 'M') {
      if (V.consumeInteger(10, C.Day) || C.Day < (C.Kind == 'J') || C.Day > 365)
        return false;
    } else if (V.consumeInteger(10, C.Month) || !V.consume_front(".") ||
               V.consumeInteger(10, C.Week) || !V.consume_front(".") ||
               V.consumeInteger(10, C.Day) || C.Month < 1 || C.Month > 12 ||
               C.Week < 1 || C.Week > 5 || C.Day < 0 || C.Day > 6) {
      return false;
    }
    return !V.consume_front("/") || zoneTime(V, C.Time);
  };
  return Change(Start.emplace()) && Change(End) && V.empty();
}

/// Reads the compiled data of the tz database (RFC 8536).
bool TimeZone::load(StringRef Name) {
  Name.consume_front(":");
  if (Name.empty() || is_contained(llvm::split(Name, '/'), ".."))
    return false;
  std::string Path = Name.str();
  if (!isAbsolute(Name)) {
    const char *Dir = std::getenv("TZDIR");
    Path = joinPath(Dir && *Dir ? Dir : "/usr/share/zoneinfo", Name);
  }
  if (!sys::fs::is_regular_file(Path))
    return false;
  auto File = MemoryBuffer::getFile(Path, false, false);
  if (!File)
    return false;
  StringRef D = (*File)->getBuffer();
  using support::endian::read32be;
  using support::endian::read64be;
  size_t Counts[6]; // UTC, standard, leaps, times, types, characters
  auto Header = [&] {
    if (D.size() < 44 || !D.starts_with("TZif"))
      return false;
    for (int I = 0; I < 6; ++I)
      Counts[I] = read32be(D.data() + 20 + I * 4);
    D = D.drop_front(44);
    return Counts[4] > 0 && all_of(Counts, [](size_t N) { return N < 65536; });
  };
  bool Wide = D.size() > 4 && D[4] >= '2';
  if (!Header())
    return false;
  auto Size = [&](size_t W) {
    return Counts[3] * (W + 1) + Counts[4] * 6 + Counts[5] +
           Counts[2] * (W + 4) + Counts[1] + Counts[0];
  };
  if (Wide) {
    // The first half is for readers that know no more than 32 bits.
    D = D.drop_front(std::min(Size(4), D.size()));
    if (!Header())
      return false;
  }
  size_t W = Wide ? 8 : 4, N = Counts[3];
  if (D.size() < Size(W))
    return false;
  const char *Times = D.data(), *Index = Times + N * W, *Types = Index + N;
  StringRef Names(Types + Counts[4] * 6, Counts[5]);
  auto Type = [&](size_t I) {
    ZoneType T;
    I = std::min(I, Counts[4] - 1);
    T.Offset = static_cast<int32_t>(read32be(Types + I * 6));
    T.Name = Names.substr(static_cast<unsigned char>(Types[I * 6 + 5]))
                 .take_until([](char C) { return !C; })
                 .str();
    return T;
  };
  First = Type(0);
  for (size_t I = 0; I < N; ++I)
    Changes.push_back({Wide ? static_cast<int64_t>(read64be(Times + I * 8))
                            : static_cast<int64_t>(static_cast<int32_t>(
                                  read32be(Times + I * 4))),
                       Type(static_cast<unsigned char>(Index[I]))});
  StringRef Rest = D.substr(Size(W));
  if (Wide && Rest.consume_front("\n"))
    rule(Rest.take_until([](char C) { return C == '\n'; }));
  return true;
}

const ZoneType &TimeZone::at(int64_t T) const {
  auto It = llvm::upper_bound(
      Changes, T, [](int64_t V, const auto &C) { return V < C.first; });
  if (It != Changes.end() || !HasRule)
    return It == Changes.begin() ? First : std::prev(It)->second;
  if (!Start)
    return Standard;
  int64_t Year =
      brokenDown(static_cast<std::time_t>(T + Standard.Offset), false).tm_year +
      int64_t(1900);
  auto When = [&](const ZoneChange &C, long Offset) {
    int64_t Day = daysTo(Year, 1, 1);
    if (C.Kind == 'M') {
      Day = daysTo(Year, C.Month, 1);
      // 1970-01-01 was a Thursday.
      int64_t First = ((Day + 4) % 7 + 7) % 7;
      int64_t Next =
          C.Month == 12 ? daysTo(Year + 1, 1, 1) : daysTo(Year, C.Month + 1, 1);
      Day += (C.Day - First + 7) % 7 + (C.Week - 1) * 7;
      if (Day >= Next)
        Day -= 7;
    } else {
      // "Jn" does not count the 29th of February.
      bool Leap = daysTo(Year, 3, 1) - daysTo(Year, 2, 1) == 29;
      Day += C.Kind == 'J' ? C.Day - 1 + (Leap && C.Day >= 60) : C.Day;
    }
    return Day * 86400 + C.Time - Offset;
  };
  int64_t From = When(*Start, Standard.Offset), To = When(End, Summer.Offset);
  bool In = From < To ? T >= From && T < To : T >= From || T < To;
  return In ? Summer : Standard;
}

static ZoneInfo zoneOf(const std::string *Zone, bool UTC) {
  ZoneInfo Z;
  if (!UTC && !Zone)
    return Z;
#ifndef _WIN32
  // On Windows the C library knows only names like "EST5EDT".
  if (const char *Own = std::getenv("TZ"); !UTC && Own && *Zone == Own)
    return Z;
#endif
  Z.K = ZoneInfo::Given;
  StringRef V = Zone && !UTC ? StringRef(*Zone) : "UTC";
  static std::mutex Mu;
  static StringMap<std::shared_ptr<const TimeZone>> Known;
  std::lock_guard<std::mutex> L(Mu);
  std::shared_ptr<const TimeZone> &K = Known[V];
  if (!K) {
    auto T = std::make_shared<TimeZone>();
    StringRef N = V;
    N.consume_front(":");
    if (N.empty() ||
        is_contained({"UTC", "GMT", "Etc/UTC", "Etc/GMT", "Zulu", "Universal"},
                     N)) {
      T->rule(N.ends_with("GMT") ? "GMT0" : "UTC0");
    } else if (!T->load(V)) {
      *T = TimeZone();
      if (!T->rule(N)) {
        Z.K = ZoneInfo::Unknown;
        return Z;
      }
    }
    K = std::move(T);
  }
  Z.Zone = K;
  return Z;
}

bool zonedTime(sys::TimePoint<> T, const std::string *Zone, bool UTC,
               ZonedTime &Out) {
  using namespace std::chrono;
  int64_t N = duration_cast<nanoseconds>(T.time_since_epoch()).count();
  int64_t Sec = N / 1000000000, Rest = N % 1000000000;
  if (Rest < 0) {
    Rest += 1000000000;
    --Sec;
  }
  Out.Seconds = static_cast<std::time_t>(Sec);
  Out.Nanoseconds = static_cast<uint32_t>(Rest);
  ZoneInfo Z = zoneOf(Zone, UTC);
  if (Z.K == ZoneInfo::Unknown)
    return false;
  if (Z.K == ZoneInfo::Given) {
    const ZoneType &Type = Z.Zone->at(Sec);
    Out.TM = brokenDown(Out.Seconds + Type.Offset, false);
    Out.Offset = Type.Offset;
    Out.Zone = Type.Name;
    return true;
  }
  Out.TM = brokenDown(Out.Seconds, true);
  Out.Offset = static_cast<long>(utcSeconds(Out.TM) - Out.Seconds);
  char Buf[128];
  Out.Zone = std::string(Buf, std::strftime(Buf, sizeof(Buf), "%Z", &Out.TM));
  return true;
}

bool timeOf(const std::tm &TM, const std::string *Zone, std::time_t &Out) {
  ZoneInfo Z = zoneOf(Zone, false);
  if (Z.K == ZoneInfo::Unknown)
    return false;
  int64_t Clock = utcSeconds(TM);
  if (Z.K == ZoneInfo::Given) {
    // An hour that comes twice is the first one; one that is left out is none.
    for (int64_t Near : {Clock - 86400, Clock + 86400}) {
      int64_t T = Clock - Z.Zone->at(Near).Offset;
      if (T + Z.Zone->at(T).Offset == Clock) {
        Out = static_cast<std::time_t>(T);
        return true;
      }
    }
    return false;
  }
  std::tm Copy = TM;
  Copy.tm_isdst = -1;
  Out = std::mktime(&Copy);
  return utcSeconds(Copy) == Clock;
}

//===----------------------------------------------------------------------===//
// Output
//===----------------------------------------------------------------------===//

static const char *const Days[] = {"Sunday",   "Monday", "Tuesday", "Wednesday",
                                   "Thursday", "Friday", "Saturday"};
static const char *const Months[] = {
    "January", "February", "March",     "April",   "May",      "June",
    "July",    "August",   "September", "October", "November", "December"};

std::string formatTime(StringRef F, const ZonedTime &T) {
  const std::tm &TM = T.TM;
  std::string Out;
  int Hour12 = TM.tm_hour % 12 ? TM.tm_hour % 12 : 12;
  int64_t Year = int64_t(TM.tm_year) + 1900;
  // The week of ISO 8601, which belongs to the year that has its Thursday.
  auto IsoWeek = [&](int64_t &Y) {
    int Day = (TM.tm_wday + 6) % 7;
    int64_t Thursday = daysTo(Year, TM.tm_mon + 1, TM.tm_mday) - Day + 3;
    Y = Year;
    if (Thursday < daysTo(Y, 1, 1))
      --Y;
    else if (Thursday >= daysTo(Y + 1, 1, 1))
      ++Y;
    return static_cast<int>((Thursday - daysTo(Y, 1, 1)) / 7 + 1);
  };
  for (size_t I = 0; I < F.size(); ++I) {
    if (F[I] != '%' || I + 1 >= F.size()) {
      Out += F[I];
      continue;
    }
    size_t Start = I++;
    char Pad = 0;
    bool Upper = false, Swap = false;
    for (; I < F.size() && StringRef("-_0^#").contains(F[I]); ++I) {
      Upper |= F[I] == '^';
      Swap |= F[I] == '#';
      if (F[I] != '^' && F[I] != '#')
        Pad = F[I];
    }
    size_t Width = 0;
    while (I < F.size() && isDigit(F[I]) && Width < 1000)
      Width = Width * 10 + (F[I++] - '0');
    unsigned Colons = 0;
    while (I < F.size() && F[I] == ':') {
      ++Colons;
      ++I;
    }
    if (I < F.size() && (F[I] == 'E' || F[I] == 'O'))
      ++I;
    if (I >= F.size()) {
      Out += F.substr(Start);
      break;
    }
    auto Text = [&](StringRef V) {
      std::string R = Upper  ? V.upper()
                      : Swap ? (V == V.upper() ? V.lower() : V.upper())
                             : V.str();
      if (R.size() < Width)
        R.insert(0, Width - R.size(), Pad == '0' ? '0' : ' ');
      Out += R;
    };
    auto Number = [&](int64_t V, size_t N, char Default = '0') {
      std::string R = std::to_string(V < 0 ? -V : V);
      char P = Pad == '_' ? ' ' : Pad ? Pad : Default;
      N = std::max(N, Width);
      if (P != '-' && R.size() < N)
        R.insert(0, N - R.size(), P);
      Out += (V < 0 ? "-" : "") + R;
    };
    auto Sub = [&](StringRef G) { Text(formatTime(G, T)); };
    switch (F[I]) {
    case '%':
      Out += '%';
      break;
    case 'n':
      Out += '\n';
      break;
    case 't':
      Out += '\t';
      break;
    case 'a':
      Text(StringRef(Days[TM.tm_wday]).take_front(3));
      break;
    case 'A':
      Text(Days[TM.tm_wday]);
      break;
    case 'b':
    case 'h':
      Text(StringRef(Months[TM.tm_mon]).take_front(3));
      break;
    case 'B':
      Text(Months[TM.tm_mon]);
      break;
    case 'c':
      Sub("%a %b %e %H:%M:%S %Y");
      break;
    case 'C':
      Number(Year / 100, 2);
      break;
    case 'd':
      Number(TM.tm_mday, 2);
      break;
    case 'D':
    case 'x':
      Sub("%m/%d/%y");
      break;
    case 'e':
      Number(TM.tm_mday, 2, ' ');
      break;
    case 'F':
      Sub("%Y-%m-%d");
      break;
    case 'g':
    case 'G':
    case 'V': {
      int64_t Y;
      int W = IsoWeek(Y);
      if (F[I] == 'V')
        Number(W, 2);
      else if (F[I] == 'g')
        Number(Y % 100, 2);
      else
        Number(Y, 4);
      break;
    }
    case 'H':
      Number(TM.tm_hour, 2);
      break;
    case 'I':
      Number(Hour12, 2);
      break;
    case 'j':
      Number(TM.tm_yday + 1, 3);
      break;
    case 'k':
      Number(TM.tm_hour, 2, ' ');
      break;
    case 'l':
      Number(Hour12, 2, ' ');
      break;
    case 'm':
      Number(TM.tm_mon + 1, 2);
      break;
    case 'M':
      Number(TM.tm_min, 2);
      break;
    case 'N': {
      std::string R;
      raw_string_ostream(R) << format("%09u", T.Nanoseconds);
      R.resize(Width && Width < 9 ? Width : 9);
      if (Pad == '-')
        while (R.size() > 1 && R.back() == '0')
          R.pop_back();
      Out += R;
      break;
    }
    case 'p':
      Text(TM.tm_hour < 12 ? "AM" : "PM");
      break;
    case 'P':
      Text(TM.tm_hour < 12 ? "am" : "pm");
      break;
    case 'q':
      Number(TM.tm_mon / 3 + 1, 1);
      break;
    case 'r':
      Sub("%I:%M:%S %p");
      break;
    case 'R':
      Sub("%H:%M");
      break;
    case 's':
      Number(T.Seconds, 1);
      break;
    case 'S':
      Number(TM.tm_sec, 2);
      break;
    case 'T':
    case 'X':
      Sub("%H:%M:%S");
      break;
    case 'u':
      Number(TM.tm_wday ? TM.tm_wday : 7, 1);
      break;
    case 'U':
      Number((TM.tm_yday + 7 - TM.tm_wday) / 7, 2);
      break;
    case 'w':
      Number(TM.tm_wday, 1);
      break;
    case 'W':
      Number((TM.tm_yday + 7 - (TM.tm_wday + 6) % 7) / 7, 2);
      break;
    case 'y':
      Number(Year % 100, 2);
      break;
    case 'Y':
      Number(Year, 4);
      break;
    case 'z': {
      long V = std::labs(T.Offset);
      raw_string_ostream OS(Out);
      OS << (T.Offset < 0 ? '-' : '+') << format("%02ld", V / 3600);
      if (Colons)
        OS << ':';
      OS << format("%02ld", V / 60 % 60);
      if (Colons > 1)
        OS << ':' << format("%02ld", V % 60);
      break;
    }
    case 'Z':
      Text(T.Zone);
      break;
    default:
      Out += F.slice(Start, I + 1);
    }
  }
  return Out;
}

//===----------------------------------------------------------------------===//
// Input
//===----------------------------------------------------------------------===//

namespace {
struct DateParser {
  StringRef S;
  std::tm TM = {};
  bool Date = false, Year = false, Time = false, Zone = false, Back = false;
  long Offset = 0;
  uint32_t Nano = 0;
  int64_t Rel[7] = {}; // years to seconds

  static int name(StringRef W, ArrayRef<const char *> L) {
    if (W.size() < 3)
      return -1;
    for (size_t I = 0; I < L.size(); ++I)
      if (StringRef(L[I]).starts_with_insensitive(W) ||
          (W.equals_insensitive("sept") && StringRef(L[I]) == "September"))
        return static_cast<int>(I);
    return -1;
  }
  void space() {
    while (!S.empty() && (isSpace(S[0]) || S[0] == ','))
      S = S.drop_front();
  }
  bool setDate(int64_t Y, int64_t M, int64_t D) {
    static const int Max[] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (Date || M < 1 || M > 12 || D < 1 || D > Max[M - 1])
      return false;
    Date = true;
    if (Y >= 0) {
      Year = true;
      TM.tm_year = static_cast<int>(Y - 1900);
    }
    TM.tm_mon = static_cast<int>(M - 1);
    TM.tm_mday = static_cast<int>(D);
    return true;
  }
  /// Digits and their number.
  bool number(int64_t &N, size_t *Len = nullptr) {
    StringRef D = S.take_while(isDigit);
    if (D.empty() || D.size() > 18 || D.getAsInteger(10, N))
      return false;
    S = S.drop_front(D.size());
    if (Len)
      *Len = D.size();
    return true;
  }
  bool fraction() {
    if (S.size() < 2 || (S[0] != '.' && S[0] != ',') || !isDigit(S[1]))
      return true;
    StringRef D = S.drop_front().take_while(isDigit);
    S = S.drop_front(D.size() + 1);
    std::string F = D.take_front(9).str();
    F.resize(9, '0');
    return !StringRef(F).getAsInteger(10, Nano);
  }
  bool time(int64_t H) {
    int64_t M, Sec = 0;
    if (Time || !S.consume_front(":") || !number(M))
      return false;
    if (S.consume_front(":") && (!number(Sec) || !fraction()))
      return false;
    StringRef Rest = S.ltrim();
    if (Rest.starts_with_insensitive("am") ||
        Rest.starts_with_insensitive("pm")) {
      if (H < 1 || H > 12)
        return false;
      H = H % 12 + (toLower(Rest[0]) == 'p' ? 12 : 0);
      S = Rest.drop_front(2);
    }
    if (H > 23 || M > 59 || Sec > 60)
      return false;
    Time = true;
    TM.tm_hour = static_cast<int>(H);
    TM.tm_min = static_cast<int>(M);
    TM.tm_sec = static_cast<int>(Sec);
    // A zone right behind it.
    if (!S.empty() && (S[0] == '+' || S[0] == '-') && S.size() > 1 &&
        isDigit(S[1]))
      return zone();
    return true;
  }
  bool zone() {
    bool West = S[0] == '-';
    S = S.drop_front();
    int64_t H, M = 0;
    size_t N;
    if (Zone || !number(H, &N) || N > 4)
      return false;
    if (N > 2) {
      M = H % 100;
      H /= 100;
    } else if (S.consume_front(":") && !number(M)) {
      return false;
    }
    if (H > 24 || M > 59)
      return false;
    Zone = true;
    Offset = static_cast<long>((H * 60 + M) * 60) * (West ? -1 : 1);
    return true;
  }
  bool unit(StringRef W, int64_t N) {
    std::string U = W.lower();
    if (U.size() > 1 && U.back() == 's' && U != "s")
      U.pop_back();
    static const std::pair<const char *, std::pair<int, int>> Units[] = {
        {"year", {0, 1}},   {"month", {1, 1}}, {"fortnight", {3, 14}},
        {"week", {3, 7}},   {"day", {3, 1}},   {"hour", {4, 1}},
        {"minute", {5, 1}}, {"min", {5, 1}},   {"second", {6, 1}},
        {"sec", {6, 1}}};
    for (const auto &X : Units)
      if (U == X.first) {
        N *= X.second.second;
        StringRef Rest = S.ltrim();
        if (Rest.take_while(isAlpha).equals_insensitive("ago")) {
          S = Rest.drop_front(3);
          N = -N;
        }
        Rel[X.second.first] += N;
        Back = true;
        return true;
      }
    return false;
  }
  bool word() {
    StringRef W = S.take_while(isAlpha);
    S = S.drop_front(W.size());
    S.consume_front(".");
    std::string L = W.lower();
    if (L == "z" || L == "utc" || L == "gmt" || L == "ut") {
      if (Zone)
        return false;
      Zone = true;
      return true;
    }
    if (L == "t")
      return Date && !Time;
    if (L == "now")
      return Back = true;
    if (L == "today" || L == "yesterday" || L == "tomorrow") {
      Rel[3] += L == "today" ? 0 : L == "tomorrow" ? 1 : -1;
      return Back = true;
    }
    if (L == "next" || L == "last") {
      space();
      StringRef U = S.take_while(isAlpha);
      S = S.drop_front(U.size());
      return unit(U, L == "next" ? 1 : -1);
    }
    if (int M = name(W, Months); M >= 0) {
      // Jan 2[, 2006] or Jan 2 15:04:05 2006
      space();
      int64_t D;
      return number(D) && !S.starts_with(":") && setDate(-1, M + 1, D);
    }
    // The day of the week adds nothing to a date.
    if (name(W, Days) >= 0) {
      space();
      Weekday = true;
      return true;
    }
    return unit(W, 1);
  }
  bool Weekday = false;
  bool parse() {
    for (space(); !S.empty(); space()) {
      if (isAlpha(S[0])) {
        if (!word())
          return false;
        continue;
      }
      bool Sign = S[0] == '+' || S[0] == '-';
      if (Sign) {
        bool Minus = S[0] == '-';
        StringRef Save = S;
        S = S.drop_front();
        int64_t N;
        size_t Len;
        StringRef Rest = S.ltrim();
        S = Rest;
        if (!number(N, &Len))
          return false;
        StringRef U = S.ltrim().take_while(isAlpha);
        StringRef At = S;
        if (!U.empty()) {
          S = S.ltrim().drop_front(U.size());
          if (unit(U, Minus ? -N : N))
            continue;
          S = At;
        }
        S = Save;
        if (!Time || !zone())
          return false;
        continue;
      }
      if (!isDigit(S[0]))
        return false;
      int64_t N, M, D;
      size_t Len;
      if (!number(N, &Len))
        return false;
      if (S.starts_with(":")) {
        if (!time(N))
          return false;
      } else if (Len == 4 && S.size() > 1 && (S[0] == '-' || S[0] == '/') &&
                 isDigit(S[1])) {
        char C = S[0];
        S = S.drop_front();
        if (!number(M) || !S.consume_front(StringRef(&C, 1)) || !number(D) ||
            !setDate(N, M, D))
          return false;
      } else if (S.starts_with("/")) {
        S = S.drop_front();
        if (!number(M))
          return false;
        int64_t Y = -1;
        if (S.consume_front("/") && (!number(Y, &Len) || Len < 4))
          return false;
        if (!setDate(Y, N, M))
          return false;
      } else if (Len == 8) {
        if (!setDate(N / 10000, N / 100 % 100, N % 100))
          return false;
      } else if (Len == 4 && Date && !Year) {
        Year = true;
        TM.tm_year = static_cast<int>(N - 1900);
      } else {
        // 2 Jan 2006, 2-Jan-2006, 3 days
        StringRef Rest = S.ltrim(" -");
        StringRef W = Rest.take_while(isAlpha);
        if (int K = name(W, Months); K >= 0) {
          S = Rest.drop_front(W.size());
          S.consume_front(".");
          StringRef Y = S.ltrim(" -,").take_while(isDigit);
          int64_t V = -1;
          if (Y.size() == 4 && !Y.getAsInteger(10, V))
            S = S.ltrim(" -,").drop_front(4);
          if (!setDate(V, K + 1, N))
            return false;
          continue;
        }
        S = Rest.drop_front(W.size());
        if (W.empty() || !unit(W, N))
          return false;
      }
    }
    return !Weekday || Date;
  }
};
} // namespace

bool parseDate(StringRef Text, const std::string *Zone, sys::TimePoint<> &T,
               std::string *Err) {
  using namespace std::chrono;
  auto Bad = [&] {
    *Err = "invalid date '" + Text.str() + "'";
    return false;
  };
  auto At = [](int64_t Sec, uint32_t Nano) {
    return sys::TimePoint<>(seconds(Sec)) + nanoseconds(Nano);
  };
  StringRef S = Text.trim();
  if (S.consume_front("@")) {
    int64_t N;
    DateParser P;
    bool Minus = S.consume_front("-");
    P.S = S;
    if (!P.number(N) || !P.fraction() || !P.S.empty() || N > 9000000000)
      return Bad();
    T = Minus ? At(-N, 0) - nanoseconds(P.Nano) : At(N, P.Nano);
    return true;
  }
  ZonedTime Now;
  sys::TimePoint<> Clock = time_point_cast<nanoseconds>(system_clock::now());
  DateParser P;
  P.S = S;
  if (!zonedTime(Clock, Zone, false, Now)) {
    *Err = "unsupported time zone '" + *Zone + "'";
    return false;
  }
  if (!P.parse())
    return Bad();
  if (P.Zone) {
    ZonedTime There = Now;
    There.TM = brokenDown(Now.Seconds + P.Offset, false);
    Now = There;
  }
  std::tm TM = P.TM;
  if (!P.Date) {
    TM.tm_mon = Now.TM.tm_mon;
    TM.tm_mday = Now.TM.tm_mday;
  }
  if (!P.Year)
    TM.tm_year = Now.TM.tm_year;
  if (!P.Time && !P.Date && P.Back) {
    TM.tm_hour = Now.TM.tm_hour;
    TM.tm_min = Now.TM.tm_min;
    TM.tm_sec = Now.TM.tm_sec;
    P.Nano = Now.Nanoseconds;
  }
  // The day must exist before anything is added.
  std::tm Check = brokenDown(utcSeconds(TM), false);
  if (Check.tm_mday != TM.tm_mday || Check.tm_mon != TM.tm_mon)
    return Bad();
  for (int64_t R : P.Rel)
    if (R > 100000000000 || R < -100000000000)
      return Bad();
  TM.tm_year += static_cast<int>(P.Rel[0]);
  TM.tm_mon += static_cast<int>(P.Rel[1]);
  TM.tm_mday += static_cast<int>(P.Rel[3]);
  // Months of another length go over into the next one.
  TM = [&] {
    std::tm N = brokenDown(utcSeconds(TM), false);
    N.tm_isdst = -1;
    return N;
  }();
  std::time_t Sec;
  if (P.Zone)
    Sec = utcSeconds(TM) - P.Offset;
  else if (!timeOf(TM, Zone, Sec))
    return Bad();
  T = At(int64_t(Sec) + P.Rel[4] * 3600 + P.Rel[5] * 60 + P.Rel[6], P.Nano);
  return true;
}

//===----------------------------------------------------------------------===//
// date
//===----------------------------------------------------------------------===//

int doDate(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "ur:d:RI::\1:",
               {{"utc", 'u'},
                {"universal", 'u'},
                {"reference", 'r'},
                {"date", 'd'},
                {"rfc-email", 'R'},
                {"rfc-2822", 'R'},
                {"iso-8601", 'I'},
                {"rfc-3339", '\1'}}))
    return 1;
  std::string Format = "%a %b %e %H:%M:%S %Z %Y";
  if (O.Rest.size() > 1)
    return S.fail("date", "extra operand '" + O.Rest[1] + "'");
  bool Given = !O.Rest.empty();
  if (Given) {
    if (O.Rest[0].empty() || O.Rest[0][0] != '+')
      return S.fail("date", "unsupported operand '" + O.Rest[0] +
                                "': the clock can't be set");
    Format = O.Rest[0].substr(1);
  }
  if (int(Given) + O.has('R') + O.has('I') + O.has('\1') > 1)
    return S.fail("date", "multiple output formats specified");
  if (O.has('d') && O.has('r'))
    return S.fail("date", "the options to specify dates for printing are "
                          "mutually exclusive");
  if (O.has('R'))
    Format = "%a, %d %b %Y %H:%M:%S %z";
  if (O.has('I') || O.has('\1')) {
    StringRef V = O.value(O.has('I') ? 'I' : '\1');
    // The name may be shortened, as in "-Is".
    for (StringRef Name : {"date", "hours", "minutes", "seconds", "ns"})
      if (!V.empty() && Name.starts_with(V))
        V = Name;
    std::string Sep = O.has('I') ? "T" : " ", Zone = "%:z";
    if (V == "date" || (V.empty() && O.has('I')))
      Format = "%Y-%m-%d";
    else if (V == "hours" && O.has('I'))
      Format = "%Y-%m-%dT%H" + Zone;
    else if (V == "minutes" && O.has('I'))
      Format = "%Y-%m-%dT%H:%M" + Zone;
    else if (V == "seconds")
      Format = "%Y-%m-%d" + Sep + "%H:%M:%S" + Zone;
    else if (V == "ns")
      Format = "%Y-%m-%d" + Sep + "%H:%M:%S" + (O.has('I') ? "," : ".") + "%N" +
               Zone;
    else
      return S.fail("date", "invalid argument '" + V.str() + "'");
  }
  static const std::string UTC = "UTC0";
  const std::string *Zone = O.has('u') ? &UTC : S.get("TZ");
  auto T = std::chrono::time_point_cast<std::chrono::nanoseconds>(
      std::chrono::system_clock::now());
  if (O.has('r')) {
    sys::fs::file_status St;
    if (std::error_code EC = sys::fs::status(S.path(O.value('r')), St))
      return S.fail("date", O.value('r').str() + ": " + EC.message());
    T = St.getLastModificationTime();
  } else if (O.has('d')) {
    std::string Err;
    if (!parseDate(O.value('d'), Zone, T, &Err))
      return S.fail("date", Err);
  }
  ZonedTime Z;
  if (!zonedTime(T, Zone, false, Z))
    return S.fail("date", "unsupported time zone '" + *Zone + "'");
  S.out(formatTime(Format, Z) + "\n");
  return 0;
}

} // namespace gmake
