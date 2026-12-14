#include "org/schedule.hpp"
#include "util/local_time.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <functional>
#include <limits>
#include <unordered_set>

namespace orgness::org {

namespace {

constexpr int kMinYear = 1970;
constexpr int kMaxYear = 9999;
constexpr int kMaxRepeaterAmount = 100000;
constexpr std::array<const char*, 7> kWeekdays = {"Sun", "Mon", "Tue", "Wed",
                                                  "Thu", "Fri", "Sat"};

bool IsAsciiSpace(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool IsAsciiDigit(char c) {
  return c >= '0' && c <= '9';
}

std::string_view TrimAscii(std::string_view sv) {
  while (!sv.empty() && IsAsciiSpace(sv.front())) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && IsAsciiSpace(sv.back())) {
    sv.remove_suffix(1);
  }
  return sv;
}

std::string_view TrimLeftHorizontal(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
    sv.remove_prefix(1);
  }
  return sv;
}

bool StartsWithIgnoreCase(std::string_view text, std::string_view prefix) {
  return text.size() >= prefix.size() &&
         EqualsIgnoreCaseAscii(text.substr(0, prefix.size()), prefix);
}

bool ParseFixedDigits(std::string_view sv, size_t count, int& out) {
  if (sv.size() != count) {
    return false;
  }
  int val = 0;
  for (char c : sv) {
    if (!IsAsciiDigit(c)) {
      return false;
    }
    val = val * 10 + (c - '0');
  }
  out = val;
  return true;
}

bool ParsePositiveInt(std::string_view sv, int max_val, int& out) {
  if (sv.empty()) {
    return false;
  }
  int64_t val = 0;
  for (char c : sv) {
    if (!IsAsciiDigit(c)) {
      return false;
    }
    val = val * 10 + (c - '0');
    if (val > max_val) {
      return false;
    }
  }
  if (val <= 0) {
    return false;
  }
  out = static_cast<int>(val);
  return true;
}

bool ParseUnitChar(char c, RepeaterUnit& out) {
  switch (c) {
    case 'm':
      out = RepeaterUnit::Minute;
      return true;
    case 'h':
      out = RepeaterUnit::Hour;
      return true;
    case 'd':
      out = RepeaterUnit::Day;
      return true;
    case 'w':
      out = RepeaterUnit::Week;
      return true;
    case 'M':
      out = RepeaterUnit::Month;
      return true;
    case 'y':
      out = RepeaterUnit::Year;
      return true;
    default:
      return false;
  }
}

char UnitChar(RepeaterUnit u) {
  switch (u) {
    case RepeaterUnit::Minute:
      return 'm';
    case RepeaterUnit::Hour:
      return 'h';
    case RepeaterUnit::Day:
      return 'd';
    case RepeaterUnit::Week:
      return 'w';
    case RepeaterUnit::Month:
      return 'M';
    case RepeaterUnit::Year:
      return 'y';
  }
  return 'd';
}

bool ParseRepeaterToken(std::string_view tok, OrgRepeater& out) {
  RepeaterKind kind = RepeaterKind::None;
  size_t pos = 0;
  if (tok.starts_with("++")) {
    kind = RepeaterKind::CatchUp;
    pos = 2;
  } else if (tok.starts_with(".+")) {
    kind = RepeaterKind::Restart;
    pos = 2;
  } else if (tok.starts_with("+")) {
    kind = RepeaterKind::Cumulative;
    pos = 1;
  } else {
    return false;
  }
  if (tok.size() <= pos + 1) {
    return false;
  }
  RepeaterUnit unit = RepeaterUnit::Day;
  if (!ParseUnitChar(tok.back(), unit)) {
    return false;
  }
  int amount = 0;
  if (!ParsePositiveInt(tok.substr(pos, tok.size() - pos - 1),
                        kMaxRepeaterAmount, amount)) {
    return false;
  }
  out = OrgRepeater{kind, amount, unit};
  return true;
}

bool IsWarningDelayToken(std::string_view tok) {
  size_t pos = 0;
  if (tok.starts_with("--")) {
    pos = 2;
  } else if (tok.starts_with("-")) {
    pos = 1;
  } else {
    return false;
  }
  if (tok.size() <= pos + 1) {
    return false;
  }
  RepeaterUnit unit = RepeaterUnit::Day;
  int amount = 0;
  return ParseUnitChar(tok.back(), unit) &&
         ParsePositiveInt(tok.substr(pos, tok.size() - pos - 1),
                          kMaxRepeaterAmount, amount);
}

bool ParseYmd(std::string_view tok, int& year, int& month, int& day) {
  if (tok.size() != 10 || tok[4] != '-' || tok[7] != '-') {
    return false;
  }
  return ParseFixedDigits(tok.substr(0, 4), 4, year) &&
         ParseFixedDigits(tok.substr(5, 2), 2, month) &&
         ParseFixedDigits(tok.substr(8, 2), 2, day) && year >= kMinYear &&
         year <= kMaxYear && month >= 1 && month <= 12 && day >= 1 && day <= 31;
}

bool ParseHm(std::string_view tok, int& hour, int& minute, bool allow_range) {
  std::string_view head = tok;
  if (allow_range) {
    const size_t dash = tok.find('-');
    if (dash != std::string_view::npos) {
      int end_h = 0;
      int end_m = 0;
      if (!ParseHm(tok.substr(dash + 1), end_h, end_m, false)) {
        return false;
      }
      head = tok.substr(0, dash);
    }
  }
  if (head.size() != 5 || head[2] != ':') {
    return false;
  }
  return ParseFixedDigits(head.substr(0, 2), 2, hour) &&
         ParseFixedDigits(head.substr(3, 2), 2, minute) && hour >= 0 &&
         hour <= 23 && minute >= 0 && minute <= 59;
}

bool IsLeapYear(int year) {
  return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

int DaysInMonth(int year, int month) {
  static constexpr std::array<int, 12> kDays = {31, 28, 31, 30, 31, 30,
                                                31, 31, 30, 31, 30, 31};
  if (month == 2 && IsLeapYear(year)) {
    return 29;
  }
  return kDays[static_cast<size_t>(std::clamp(month, 1, 12) - 1)];
}

std::optional<std::tm> ToLocalTm(std::chrono::system_clock::time_point tp) {
  const std::time_t tt = std::chrono::system_clock::to_time_t(tp);
  std::tm out{};
  if (util::LocalTime(&tt, &out) == nullptr) {
    return std::nullopt;
  }
  return out;
}

std::optional<OrgTimestamp> BuildValidatedTimestamp(bool active,
                                                    int year,
                                                    int month,
                                                    int day,
                                                    int hour,
                                                    int minute,
                                                    bool has_time,
                                                    OrgRepeater repeater,
                                                    std::string_view raw_text) {
  if (year < kMinYear || year > kMaxYear || month < 1 || month > 12 ||
      day < 1 || day > DaysInMonth(year, month) || hour < 0 || hour > 23 ||
      minute < 0 || minute > 59) {
    return std::nullopt;
  }
  std::tm tm{};
  tm.tm_year = year - 1900;
  tm.tm_mon = month - 1;
  tm.tm_mday = day;
  tm.tm_hour = has_time ? hour : 0;
  tm.tm_min = has_time ? minute : 0;
  tm.tm_sec = 0;
  tm.tm_isdst = -1;
  const std::time_t tt = std::mktime(&tm);
  if (tt == static_cast<std::time_t>(-1)) {
    return std::nullopt;
  }
  std::tm check{};
  if (util::LocalTime(&tt, &check) == nullptr) {
    return std::nullopt;
  }
  if (check.tm_year + 1900 != year || check.tm_mon + 1 != month ||
      check.tm_mday != day) {
    return std::nullopt;
  }
  OrgTimestamp ts;
  ts.active = active;
  ts.year = check.tm_year + 1900;
  ts.month = check.tm_mon + 1;
  ts.day = check.tm_mday;
  ts.hour = has_time ? check.tm_hour : 0;
  ts.minute = has_time ? check.tm_min : 0;
  ts.has_time = has_time;
  ts.repeater = repeater;
  ts.time_point = std::chrono::system_clock::from_time_t(tt);
  ts.raw = raw_text.empty() ? FormatOrgTimestamp(ts) : std::string(raw_text);
  return ts;
}

std::optional<OrgTimestamp> AddCalendarOffset(const OrgTimestamp& anchor,
                                              RepeaterUnit unit,
                                              int64_t total_units,
                                              bool active,
                                              bool has_time,
                                              OrgRepeater repeater) {
  if (total_units < 0) {
    return std::nullopt;
  }
  if (unit == RepeaterUnit::Month || unit == RepeaterUnit::Year) {
    const int64_t add_months =
        (unit == RepeaterUnit::Year) ? (total_units * 12) : total_units;
    const int64_t zero_month =
        static_cast<int64_t>(anchor.year) * 12 + (anchor.month - 1) + add_months;
    const int64_t y64 = zero_month / 12;
    const int m = static_cast<int>(zero_month % 12) + 1;
    if (y64 < kMinYear || y64 > kMaxYear) {
      return std::nullopt;
    }
    const int y = static_cast<int>(y64);
    const int d = std::min(anchor.day, DaysInMonth(y, m));
    return BuildValidatedTimestamp(active, y, m, d, anchor.hour, anchor.minute,
                                   has_time, repeater, {});
  }
  if (unit == RepeaterUnit::Day || unit == RepeaterUnit::Week) {
    const int64_t add_days =
        (unit == RepeaterUnit::Week) ? (total_units * 7) : total_units;
    if (add_days > 4'000'000) {
      return std::nullopt;
    }
    std::tm tm{};
    tm.tm_year = anchor.year - 1900;
    tm.tm_mon = anchor.month - 1;
    tm.tm_mday = anchor.day + static_cast<int>(add_days);
    tm.tm_hour = has_time ? anchor.hour : 0;
    tm.tm_min = has_time ? anchor.minute : 0;
    tm.tm_sec = 0;
    tm.tm_isdst = -1;
    const std::time_t tt = std::mktime(&tm);
    if (tt == static_cast<std::time_t>(-1)) {
      return std::nullopt;
    }
    const auto check = ToLocalTm(std::chrono::system_clock::from_time_t(tt));
    if (!check || check->tm_year + 1900 > kMaxYear) {
      return std::nullopt;
    }
    OrgTimestamp ts;
    ts.active = active;
    ts.year = check->tm_year + 1900;
    ts.month = check->tm_mon + 1;
    ts.day = check->tm_mday;
    ts.hour = has_time ? check->tm_hour : 0;
    ts.minute = has_time ? check->tm_min : 0;
    ts.has_time = has_time;
    ts.repeater = repeater;
    ts.time_point = std::chrono::system_clock::from_time_t(tt);
    ts.raw = FormatOrgTimestamp(ts);
    return ts;
  }
  const int64_t step_sec = (unit == RepeaterUnit::Hour) ? 3600 : 60;
  if (total_units > std::numeric_limits<int64_t>::max() / step_sec) {
    return std::nullopt;
  }
  const auto target_tp =
      anchor.time_point + std::chrono::seconds(total_units * step_sec);
  return MakeLocalTimestamp(target_tp, active, /*has_time=*/true, repeater);
}

std::vector<std::string_view> SplitWs(std::string_view text) {
  std::vector<std::string_view> out;
  size_t i = 0;
  while (i < text.size()) {
    while (i < text.size() && IsAsciiSpace(text[i])) {
      ++i;
    }
    if (i >= text.size()) {
      break;
    }
    const size_t start = i;
    while (i < text.size() && !IsAsciiSpace(text[i])) {
      ++i;
    }
    out.push_back(text.substr(start, i - start));
  }
  return out;
}

bool IsLikelyWeekdayToken(std::string_view tok) {
  if (tok.empty()) {
    return false;
  }
  const unsigned char first = static_cast<unsigned char>(tok.front());
  if (IsAsciiDigit(static_cast<char>(first)) || first == '+' || first == '-' ||
      first == '.') {
    return false;
  }
  return tok.find(':') == std::string_view::npos;
}

std::optional<OrgTimestamp> ParseDateTokens(
    const std::vector<std::string_view>& toks,
    bool active,
    bool allow_range_and_warning,
    std::string_view raw_text) {
  if (toks.empty()) {
    return std::nullopt;
  }
  int year = 0;
  int month = 0;
  int day = 0;
  if (!ParseYmd(toks[0], year, month, day)) {
    return std::nullopt;
  }
  size_t idx = 1;
  if (idx < toks.size() && IsLikelyWeekdayToken(toks[idx])) {
    ++idx;
  }
  bool has_time = false;
  int hour = 0;
  int minute = 0;
  if (idx < toks.size() &&
      ParseHm(toks[idx], hour, minute, allow_range_and_warning)) {
    has_time = true;
    ++idx;
  }
  OrgRepeater repeater;
  bool saw_warning = false;
  for (; idx < toks.size(); ++idx) {
    OrgRepeater parsed_rep;
    if (!repeater.Valid() && ParseRepeaterToken(toks[idx], parsed_rep)) {
      repeater = parsed_rep;
    } else if (allow_range_and_warning && !saw_warning &&
               IsWarningDelayToken(toks[idx])) {
      saw_warning = true;
    } else {
      return std::nullopt;
    }
  }
  return BuildValidatedTimestamp(active, year, month, day, hour, minute,
                                 has_time, repeater, raw_text);
}

struct PlanningFieldMatch {
  enum class Kind { Scheduled, Deadline, Closed };
  Kind kind;
  size_t start = 0;
  size_t end = 0;
  std::string_view raw_ts;
};

std::vector<PlanningFieldMatch> ScanPlanningFields(std::string_view line) {
  std::vector<PlanningFieldMatch> out;
  size_t i = 0;
  while (i < line.size()) {
    if (line[i] == '<' || line[i] == '[') {
      const char close = (line[i] == '<') ? '>' : ']';
      const size_t end = line.find(close, i + 1);
      if (end == std::string_view::npos) {
        break;
      }
      i = end + 1;
      continue;
    }
    const bool at_boundary = (i == 0 || line[i - 1] == ' ' || line[i - 1] == '\t');
    if (at_boundary) {
      const std::string_view tail = line.substr(i);
      PlanningFieldMatch::Kind kind = PlanningFieldMatch::Kind::Scheduled;
      size_t kw_len = 0;
      if (StartsWithIgnoreCase(tail, "SCHEDULED:")) {
        kind = PlanningFieldMatch::Kind::Scheduled;
        kw_len = 10;
      } else if (StartsWithIgnoreCase(tail, "DEADLINE:")) {
        kind = PlanningFieldMatch::Kind::Deadline;
        kw_len = 9;
      } else if (StartsWithIgnoreCase(tail, "CLOSED:")) {
        kind = PlanningFieldMatch::Kind::Closed;
        kw_len = 7;
      }
      if (kw_len > 0) {
        size_t ts_start = i + kw_len;
        while (ts_start < line.size() &&
               (line[ts_start] == ' ' || line[ts_start] == '\t')) {
          ++ts_start;
        }
        if (ts_start < line.size() &&
            (line[ts_start] == '<' || line[ts_start] == '[')) {
          const char close = (line[ts_start] == '<') ? '>' : ']';
          const size_t ts_end = line.find(close, ts_start + 1);
          if (ts_end != std::string_view::npos) {
            out.push_back({kind, i, ts_end + 1,
                           line.substr(ts_start, ts_end + 1 - ts_start)});
            i = ts_end + 1;
            continue;
          }
        }
      }
    }
    ++i;
  }
  return out;
}

std::chrono::system_clock::time_point FloorToMinute(
    std::chrono::system_clock::time_point tp) {
  const std::time_t tt = std::chrono::system_clock::to_time_t(tp);
  const std::time_t floored = tt - (tt >= 0 ? (tt % 60) : ((60 + (tt % 60)) % 60));
  return std::chrono::system_clock::from_time_t(floored);
}

void WalkDocumentOrder(const OrgDocument& doc,
                       const std::function<void(const OrgNode&)>& fn) {
  std::unordered_set<std::string> visited;
  std::function<void(const std::string&)> dfs = [&](const std::string& id) {
    if (!visited.insert(id).second) {
      return;
    }
    const OrgNode* node = doc.Find(id);
    if (!node) {
      return;
    }
    fn(*node);
    for (const auto& cid : node->children) {
      dfs(cid);
    }
  };
  for (const auto& rid : doc.root_ids) {
    dfs(rid);
  }
}

}  // namespace

bool IsPlanningLineText(std::string_view line) {
  const std::string_view t = TrimLeftHorizontal(line);
  return StartsWithIgnoreCase(t, "SCHEDULED:") ||
         StartsWithIgnoreCase(t, "DEADLINE:") ||
         StartsWithIgnoreCase(t, "CLOSED:");
}

std::optional<PlanningLineSpan> FindLeadingPlanningLine(
    std::string_view slice) {
  const size_t first_nl = slice.find('\n');
  if (first_nl == std::string_view::npos || first_nl + 1 >= slice.size()) {
    return std::nullopt;
  }
  const size_t start = first_nl + 1;
  const size_t nl = slice.find('\n', start);
  const size_t end_raw = (nl == std::string_view::npos) ? slice.size() : nl;
  size_t end_excl = end_raw;
  if (end_excl > start && slice[end_excl - 1] == '\r') {
    --end_excl;
  }
  if (!IsPlanningLineText(slice.substr(start, end_excl - start))) {
    return std::nullopt;
  }
  const size_t end_incl =
      (nl == std::string_view::npos) ? slice.size() : (nl + 1);
  return PlanningLineSpan{start, end_excl, end_incl,
                          SchedulePlacement::BeforeProperties};
}

std::optional<PlanningLineSpan> FindNodePlanningLine(std::string_view slice) {
  if (auto leading = FindLeadingPlanningLine(slice)) {
    return leading;
  }
  const size_t hdr = NodeHeaderEndOffset(slice);
  if (hdr >= slice.size() || slice[hdr] != '\n' || hdr + 1 >= slice.size()) {
    return std::nullopt;
  }
  const size_t start = hdr + 1;
  const size_t nl = slice.find('\n', start);
  const size_t end_raw = (nl == std::string_view::npos) ? slice.size() : nl;
  size_t end_excl = end_raw;
  if (end_excl > start && slice[end_excl - 1] == '\r') {
    --end_excl;
  }
  if (!IsPlanningLineText(slice.substr(start, end_excl - start))) {
    return std::nullopt;
  }
  const size_t end_incl =
      (nl == std::string_view::npos) ? slice.size() : (nl + 1);
  return PlanningLineSpan{start, end_excl, end_incl,
                          SchedulePlacement::AfterProperties};
}

std::optional<OrgTimestamp> ParseOrgTimestamp(std::string_view text) {
  const std::string_view t = TrimAscii(text);
  if (t.size() < 12) {
    return std::nullopt;
  }
  const bool active = (t.front() == '<' && t.back() == '>');
  const bool inactive = (t.front() == '[' && t.back() == ']');
  if (!active && !inactive) {
    return std::nullopt;
  }
  const std::string_view inner = t.substr(1, t.size() - 2);
  if (inner.find_first_of("<>[]") != std::string_view::npos) {
    return std::nullopt;
  }
  return ParseDateTokens(SplitWs(inner), active,
                         /*allow_range_and_warning=*/true, t);
}

std::string FormatOrgTimestamp(const OrgTimestamp& ts) {
  std::tm tm{};
  tm.tm_year = ts.year - 1900;
  tm.tm_mon = ts.month - 1;
  tm.tm_mday = ts.day;
  tm.tm_hour = ts.has_time ? ts.hour : 0;
  tm.tm_min = ts.has_time ? ts.minute : 0;
  tm.tm_sec = 0;
  tm.tm_isdst = -1;
  std::time_t tt = std::mktime(&tm);
  int wday = 0;
  if (tt != static_cast<std::time_t>(-1)) {
    std::tm check{};
    if (util::LocalTime(&tt, &check) != nullptr && check.tm_wday >= 0 &&
        check.tm_wday < 7) {
      wday = check.tm_wday;
    }
  }
  char buf[64];
  if (ts.has_time) {
    std::snprintf(buf, sizeof(buf), "%c%04d-%02d-%02d %s %02d:%02d",
                  ts.active ? '<' : '[', ts.year, ts.month, ts.day,
                  kWeekdays[static_cast<size_t>(wday)], ts.hour, ts.minute);
  } else {
    std::snprintf(buf, sizeof(buf), "%c%04d-%02d-%02d %s",
                  ts.active ? '<' : '[', ts.year, ts.month, ts.day,
                  kWeekdays[static_cast<size_t>(wday)]);
  }
  std::string out(buf);
  if (ts.repeater.Valid()) {
    out.push_back(' ');
    switch (ts.repeater.kind) {
      case RepeaterKind::Cumulative:
        out.push_back('+');
        break;
      case RepeaterKind::CatchUp:
        out += "++";
        break;
      case RepeaterKind::Restart:
        out += ".+";
        break;
      case RepeaterKind::None:
        break;
    }
    out += std::to_string(ts.repeater.amount);
    out.push_back(UnitChar(ts.repeater.unit));
  }
  out.push_back(ts.active ? '>' : ']');
  return out;
}

OrgTimestamp MakeLocalTimestamp(std::chrono::system_clock::time_point tp,
                                bool active,
                                bool has_time,
                                OrgRepeater repeater) {
  const auto floored = FloorToMinute(tp);
  const auto tm_opt = ToLocalTm(floored);
  OrgTimestamp ts;
  ts.active = active;
  ts.has_time = has_time;
  ts.repeater = repeater;
  if (tm_opt) {
    ts.year = tm_opt->tm_year + 1900;
    ts.month = tm_opt->tm_mon + 1;
    ts.day = tm_opt->tm_mday;
    ts.hour = has_time ? tm_opt->tm_hour : 0;
    ts.minute = has_time ? tm_opt->tm_min : 0;
  }
  if (!has_time && tm_opt) {
    std::tm mid = *tm_opt;
    mid.tm_hour = 0;
    mid.tm_min = 0;
    mid.tm_sec = 0;
    mid.tm_isdst = -1;
    const std::time_t tt = std::mktime(&mid);
    ts.time_point = (tt != static_cast<std::time_t>(-1))
                        ? std::chrono::system_clock::from_time_t(tt)
                        : floored;
  } else {
    ts.time_point = floored;
  }
  ts.raw = FormatOrgTimestamp(ts);
  return ts;
}

std::optional<OrgTimestamp> ParseUserScheduleInput(
    std::string_view input,
    std::chrono::system_clock::time_point now) {
  std::string_view t = TrimAscii(input);
  if (t.empty()) {
    return std::nullopt;
  }
  if ((t.front() == '<' && t.back() == '>') ||
      (t.front() == '[' && t.back() == ']')) {
    t = TrimAscii(t.substr(1, t.size() - 2));
  }
  if (t.find_first_of("<>[]") != std::string_view::npos) {
    return std::nullopt;
  }
  const auto toks = SplitWs(t);
  if (toks.empty()) {
    return std::nullopt;
  }

  // Relative offset: "+15m [+1h]" or "in 15m [+1h]".
  const bool has_in_kw = EqualsIgnoreCaseAscii(toks[0], "in");
  if (has_in_kw || toks[0].starts_with('+')) {
    const size_t dur_idx = has_in_kw ? 1 : 0;
    if (dur_idx >= toks.size() || toks.size() > dur_idx + 2) {
      return std::nullopt;
    }
    std::string_view dur = toks[dur_idx];
    if (dur.starts_with('+')) {
      dur.remove_prefix(1);
    }
    if (dur.size() < 2) {
      return std::nullopt;
    }
    RepeaterUnit unit = RepeaterUnit::Minute;
    int amount = 0;
    if (!ParseUnitChar(dur.back(), unit) ||
        !ParsePositiveInt(dur.substr(0, dur.size() - 1), kMaxRepeaterAmount,
                          amount)) {
      return std::nullopt;
    }
    OrgRepeater rep;
    if (dur_idx + 1 < toks.size() &&
        !ParseRepeaterToken(toks[dur_idx + 1], rep)) {
      return std::nullopt;
    }
    const OrgTimestamp base =
        MakeLocalTimestamp(FloorToMinute(now), /*active=*/true, /*has_time=*/true);
    return AddCalendarOffset(base, unit, amount, /*active=*/true,
                             /*has_time=*/true, rep);
  }

  // Time-only: "HH:MM [repeater]" (today if strictly after now, else tomorrow).
  int hour = 0;
  int minute = 0;
  if (ParseHm(toks[0], hour, minute, /*allow_range=*/false)) {
    if (toks.size() > 2) {
      return std::nullopt;
    }
    OrgRepeater rep;
    if (toks.size() == 2 && !ParseRepeaterToken(toks[1], rep)) {
      return std::nullopt;
    }
    const auto local_now = ToLocalTm(now);
    if (!local_now) {
      return std::nullopt;
    }
    auto cand = BuildValidatedTimestamp(
        /*active=*/true, local_now->tm_year + 1900, local_now->tm_mon + 1,
        local_now->tm_mday, hour, minute, /*has_time=*/true, rep, {});
    if (!cand) {
      return std::nullopt;
    }
    if (cand->time_point <= now) {
      return AddCalendarOffset(*cand, RepeaterUnit::Day, 1, /*active=*/true,
                               /*has_time=*/true, rep);
    }
    return cand;
  }

  // Absolute date: "YYYY-MM-DD [Day] [HH:MM] [repeater]".
  auto parsed = ParseDateTokens(toks, /*active=*/true,
                                /*allow_range_and_warning=*/false, {});
  if (parsed) {
    parsed->raw = FormatOrgTimestamp(*parsed);
  }
  return parsed;
}

std::optional<OrgTimestamp> AdvanceTimestampPast(
    const OrgTimestamp& ts,
    std::chrono::system_clock::time_point now) {
  if (!ts.repeater.Valid()) {
    return std::nullopt;
  }
  const RepeaterUnit unit = ts.repeater.unit;
  const int64_t amount = ts.repeater.amount;
  const bool next_has_time =
      ts.has_time || unit == RepeaterUnit::Minute || unit == RepeaterUnit::Hour;

  if (ts.repeater.kind == RepeaterKind::Restart) {
    const OrgTimestamp base =
        MakeLocalTimestamp(FloorToMinute(now), ts.active, next_has_time,
                           ts.repeater);
    for (int64_t k = 1; k <= 16; ++k) {
      auto cand = AddCalendarOffset(base, unit, k * amount, ts.active,
                                    next_has_time, ts.repeater);
      if (!cand) {
        return std::nullopt;
      }
      if (cand->time_point > now) {
        return cand;
      }
    }
    return std::nullopt;
  }

  int64_t k = 1;
  if (ts.time_point <= now) {
    const int64_t diff_sec =
        std::chrono::duration_cast<std::chrono::seconds>(now - ts.time_point)
            .count();
    if (unit == RepeaterUnit::Minute) {
      k = std::max<int64_t>(1, diff_sec / (amount * 60));
    } else if (unit == RepeaterUnit::Hour) {
      k = std::max<int64_t>(1, diff_sec / (amount * 3600));
    } else if (unit == RepeaterUnit::Day) {
      k = std::max<int64_t>(1, diff_sec / (amount * 86400) - 1);
    } else if (unit == RepeaterUnit::Week) {
      k = std::max<int64_t>(1, diff_sec / (amount * 604800) - 1);
    } else if (const auto lnow = ToLocalTm(now)) {
      const int64_t months =
          static_cast<int64_t>((lnow->tm_year + 1900) - ts.year) * 12 +
          ((lnow->tm_mon + 1) - ts.month);
      const int64_t step_m = (unit == RepeaterUnit::Year) ? (amount * 12) : amount;
      k = std::max<int64_t>(1, months / step_m - 1);
    }
  }
  for (int iter = 0; iter < 64; ++iter, ++k) {
    if (k > std::numeric_limits<int64_t>::max() / amount) {
      return std::nullopt;
    }
    auto cand = AddCalendarOffset(ts, unit, k * amount, ts.active,
                                  next_has_time, ts.repeater);
    if (!cand) {
      return std::nullopt;
    }
    if (cand->time_point > now) {
      return cand;
    }
  }
  return std::nullopt;
}

NodePlanning ParsePlanningLine(std::string_view line) {
  NodePlanning out;
  for (const auto& f : ScanPlanningFields(line)) {
    auto parsed = ParseOrgTimestamp(f.raw_ts);
    if (!parsed) {
      continue;
    }
    if (f.kind == PlanningFieldMatch::Kind::Scheduled && !out.scheduled) {
      out.scheduled = std::move(parsed);
    } else if (f.kind == PlanningFieldMatch::Kind::Deadline && !out.deadline) {
      out.deadline = std::move(parsed);
    } else if (f.kind == PlanningFieldMatch::Kind::Closed && !out.closed) {
      out.closed = std::move(parsed);
    }
  }
  return out;
}

NodePlanning ExtractNodePlanning(const OrgDocument& doc,
                                 const OrgNode& node,
                                 SchedulePlacement* placement_out) {
  if (placement_out) {
    *placement_out = SchedulePlacement::None;
  }
  const std::string_view slice = doc.NodeRawSlice(node);
  const auto span = FindNodePlanningLine(slice);
  if (!span) {
    return {};
  }
  if (placement_out) {
    *placement_out = span->placement;
  }
  return ParsePlanningLine(
      slice.substr(span->line_start, span->line_end_excl_nl - span->line_start));
}

std::string RewritePlanningLine(
    std::string_view existing_line,
    const std::optional<std::string>* new_scheduled,
    const std::optional<std::string>* new_closed,
    const std::optional<std::string>* new_deadline) {
  size_t indent_len = 0;
  while (indent_len < existing_line.size() &&
         (existing_line[indent_len] == ' ' ||
          existing_line[indent_len] == '\t')) {
    ++indent_len;
  }
  const std::string_view indent = existing_line.substr(0, indent_len);
  const std::string_view body = existing_line.substr(indent_len);
  const auto fields = ScanPlanningFields(body);

  bool replaced_sched = false;
  bool replaced_closed = false;
  bool replaced_deadline = false;
  std::vector<std::string> pieces;
  auto push_trimmed = [&](std::string_view chunk) {
    const std::string_view t = TrimAscii(chunk);
    if (!t.empty()) {
      pieces.emplace_back(t);
    }
  };
  size_t cursor = 0;
  for (const auto& f : fields) {
    if (f.start > cursor) {
      push_trimmed(body.substr(cursor, f.start - cursor));
    }
    if (f.kind == PlanningFieldMatch::Kind::Scheduled &&
        new_scheduled != nullptr) {
      if (!replaced_sched && new_scheduled->has_value() &&
          !new_scheduled->value().empty()) {
        pieces.push_back("SCHEDULED: " + new_scheduled->value());
      }
      replaced_sched = true;
    } else if (f.kind == PlanningFieldMatch::Kind::Closed &&
               new_closed != nullptr) {
      if (!replaced_closed && new_closed->has_value() &&
          !new_closed->value().empty()) {
        pieces.push_back("CLOSED: " + new_closed->value());
      }
      replaced_closed = true;
    } else if (f.kind == PlanningFieldMatch::Kind::Deadline &&
               new_deadline != nullptr) {
      if (!replaced_deadline && new_deadline->has_value() &&
          !new_deadline->value().empty()) {
        pieces.push_back("DEADLINE: " + new_deadline->value());
      }
      replaced_deadline = true;
    } else {
      push_trimmed(body.substr(f.start, f.end - f.start));
    }
    cursor = f.end;
  }
  if (cursor < body.size()) {
    push_trimmed(body.substr(cursor));
  }

  if (new_scheduled != nullptr && !replaced_sched &&
      new_scheduled->has_value() && !new_scheduled->value().empty()) {
    size_t ins = 0;
    if (!pieces.empty() && StartsWithIgnoreCase(pieces.front(), "CLOSED:")) {
      ins = 1;
    }
    pieces.insert(pieces.begin() + static_cast<ptrdiff_t>(ins),
                  "SCHEDULED: " + new_scheduled->value());
  }
  if (new_closed != nullptr && !replaced_closed && new_closed->has_value() &&
      !new_closed->value().empty()) {
    pieces.insert(pieces.begin(), "CLOSED: " + new_closed->value());
  }
  if (new_deadline != nullptr && !replaced_deadline &&
      new_deadline->has_value() && !new_deadline->value().empty()) {
    pieces.push_back("DEADLINE: " + new_deadline->value());
  }

  if (pieces.empty()) {
    return {};
  }
  std::string out(indent);
  for (size_t i = 0; i < pieces.size(); ++i) {
    if (i > 0) {
      out.push_back(' ');
    }
    out += pieces[i];
  }
  return out;
}

bool IsNodeClosedHeading(const OrgNode& node) {
  const std::string_view title = TrimAscii(node.title);
  if (title.empty()) {
    return false;
  }
  size_t end = 0;
  while (end < title.size() && !IsAsciiSpace(title[end])) {
    ++end;
  }
  const std::string_view first = title.substr(0, end);
  return EqualsIgnoreCaseAscii(first, "DONE") ||
         EqualsIgnoreCaseAscii(first, "CANCELLED");
}

bool IsNodeScheduleEligible(const OrgDocument& doc, const OrgNode& node) {
  (void)doc;
  if (node.kind != NodeKind::User && node.kind != NodeKind::Merge) {
    return false;
  }
  return !IsNodeClosedHeading(node);
}

std::vector<std::string> CollectDueScheduledNodeIds(
    const OrgDocument& doc,
    std::chrono::system_clock::time_point now) {
  std::vector<std::string> due;
  WalkDocumentOrder(doc, [&](const OrgNode& node) {
    if (!IsNodeScheduleEligible(doc, node)) {
      return;
    }
    const NodePlanning plan = ExtractNodePlanning(doc, node);
    if (plan.scheduled && plan.scheduled->active &&
        plan.scheduled->time_point <= now) {
      due.push_back(node.id);
    }
  });
  return due;
}

std::optional<std::chrono::system_clock::time_point> NextScheduledWakeup(
    const OrgDocument& doc,
    std::chrono::system_clock::time_point now) {
  std::optional<std::chrono::system_clock::time_point> earliest;
  WalkDocumentOrder(doc, [&](const OrgNode& node) {
    if (!IsNodeScheduleEligible(doc, node)) {
      return;
    }
    const NodePlanning plan = ExtractNodePlanning(doc, node);
    if (!plan.scheduled || !plan.scheduled->active) {
      return;
    }
    const auto tp = std::max(plan.scheduled->time_point, now);
    if (!earliest || tp < *earliest) {
      earliest = tp;
    }
  });
  return earliest;
}

std::string FormatRelativeDuration(std::chrono::seconds delta) {
  const bool overdue = delta.count() < 0;
  int64_t secs = overdue ? -delta.count() : delta.count();
  std::string mag;
  if (secs < 60) {
    mag = std::to_string(std::max<int64_t>(0, secs)) + "s";
  } else if (secs < 3600) {
    mag = std::to_string(secs / 60) + "m";
  } else if (secs < 86400) {
    const int64_t h = secs / 3600;
    const int64_t m = (secs % 3600) / 60;
    mag = std::to_string(h) + "h";
    if (m > 0) {
      mag += " " + std::to_string(m) + "m";
    }
  } else {
    const int64_t d = secs / 86400;
    const int64_t h = (secs % 86400) / 3600;
    mag = std::to_string(d) + "d";
    if (h > 0 && d < 7) {
      mag += " " + std::to_string(h) + "h";
    }
  }
  return overdue ? ("overdue " + mag) : ("in " + mag);
}

}  // namespace orgness::org
