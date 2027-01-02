#pragma once
// REV-03 & REV-04: Three-layer financial value parser, fixed-point SUM auditor,
// and conservative financial business rules.
//
// Zero GUI / Win32 / OpenCV dependencies so unit_tests, xlsx.h, proofread_engine.h,
// and gui.cpp share the exact same deterministic financial semantics.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <vector>

#include "ooxml_common.h"

namespace tr {
namespace fin {

enum class CurrencyKind : uint8_t {
  None = 0,
  Cny = 1,  // ¥ / ￥ / RMB / CNY
  Usd = 2,  // $ / US$ / USD
  Eur = 3,  // € / EUR
  Gbp = 4,  // £ / GBP
  Hkd = 5,  // HK$ / HKD
};

enum class UnitScale : uint8_t {
  None = 0,
  Yuan = 1,      // 元
  WanYuan = 2,   // 万 / 万元
  YiYuan = 3,    // 亿 / 亿元
};

enum class SemanticKind : uint8_t {
  Empty = 0,
  Text = 1,
  Integer = 2,
  Decimal = 3,
  Currency = 4,
  Percent = 5,
  Date = 6,
  Identifier = 7,       // ID card, bank card, account, leading-zero code, >15-digit number
  PlaceholderDash = 8,  // "-", "--", "—", "–" (distinct from blank and from 0)
  Ambiguous = 9,        // e.g. "03/04/05", "1.234,56", malformed commas "1,234,56"
};

// Fixed-point scale: 1 unit = 1,000,000 micros (6 fractional digits).
constexpr int64_t kFixedScale = 1000000LL;
// Safe bound for int64 fixed-point (<= 9e12 units -> <= 9e18 micros, no overflow on sums of <= 1000 rows).
constexpr int64_t kMaxSafeFixedInt = 900000000000LL;

// 3-layer value model required by REV-03:
//   Layer 1: rawText         (verbatim source/edited text, always visible & preserved)
//   Layer 2: semantic*       (candidate parsed meaning, fixed-point value, currency/unit, reason)
//   Layer 3: exportAsNumber  (whether smart-type export may emit numeric/date cell vs text)
struct CellValueLayers {
  std::string rawText;
  SemanticKind kind = SemanticKind::Empty;

  bool okNumeric = false;      // numeric or percent or currency (NOT date, NOT identifier)
  bool isDate = false;
  bool isPercent = false;
  bool isAccountingNeg = false;
  bool hasThousandsSep = false;
  bool hasDecimals = false;
  int fracDigits = 0;

  CurrencyKind currency = CurrencyKind::None;
  UnitScale unitScale = UnitScale::None;

  bool hasExactFixed = false;
  int64_t scaledMicros = 0;    // exact value * 1e6 (for percent: percentage points * 1e6, e.g. 1.20% -> 1200000)
  double numericValue = 0.0;   // Excel numeric value (for percent: 0.012; for date: Excel serial)

  bool exportAsNumber = false; // Layer 3 decision (always false if forceText or Identifier/Ambiguous/UnitScale!=None)
  std::string reason;          // machine-readable explanation of parse or preservation decision
};

inline std::string trimAsciiSpaces(const std::string& raw) {
  size_t b = 0, e = raw.size();
  while (b < e && (raw[b] == ' ' || raw[b] == '\t' || raw[b] == '\r' || raw[b] == '\n')) ++b;
  while (e > b && (raw[e - 1] == ' ' || raw[e - 1] == '\t' || raw[e - 1] == '\r' || raw[e - 1] == '\n')) --e;
  return raw.substr(b, e - b);
}

inline int64_t daysFromCivil(int y, int m, int d) {
  y -= (m <= 2) ? 1 : 0;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153u * static_cast<unsigned>(m + (m > 2 ? -3 : 9)) + 2u) / 5u +
                       static_cast<unsigned>(d) - 1u;
  const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
  return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
}

inline bool isLeapYear(int y) {
  return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

inline bool isPlaceholderDash(const std::string& s) {
  return s == "-" || s == "--" || s == "---" ||
         s == "\xE2\x80\x94" ||  // — (em dash)
         s == "\xE2\x80\x93" ||  // – (en dash)
         s == "\xE2\x80\x94\xE2\x80\x94" ||
         s == "\xEF\xBC\x8D";    // － (fullwidth hyphen-minus)
}

inline bool isAmbiguousShortDate(const std::string& s) {
  // e.g. "03/04/05", "03-04-05", "3/4/24" — 2-digit year cannot be safely disambiguated without locale/context
  if (s.size() < 6 || s.size() > 8) return false;
  char sep = 0;
  int parts[3] = {0, 0, 0};
  int lens[3] = {0, 0, 0};
  int p = 0;
  for (char ch : s) {
    if (ch >= '0' && ch <= '9') {
      if (p > 2) return false;
      parts[p] = parts[p] * 10 + (ch - '0');
      ++lens[p];
    } else if (ch == '/' || ch == '-' || ch == '.') {
      if (sep == 0) sep = ch;
      else if (ch != sep) return false;
      if (p >= 2 || lens[p] == 0) return false;
      ++p;
    } else {
      return false;
    }
  }
  return p == 2 && lens[0] >= 1 && lens[0] <= 2 && lens[1] >= 1 && lens[1] <= 2 &&
         lens[2] >= 1 && lens[2] <= 2;
}

inline bool tryParseUnambiguousDate(const std::string& s, double& serialOut,
                                    int* outY = nullptr, int* outM = nullptr, int* outD = nullptr) {
  if (s.size() < 8 || s.size() > 20) return false;
  int y = 0, m = 0, d = 0;
  bool parsed = false;

  // Format 1: YYYY-M-D, YYYY/M/D, YYYY.M.D (4-digit year + matching separator)
  if (s.size() <= 10 && s[0] >= '1' && s[0] <= '2') {
    char sep = 0;
    size_t i = 0;
    int yr = 0, yrDigits = 0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
      yr = yr * 10 + (s[i++] - '0');
      ++yrDigits;
    }
    if (yrDigits == 4 && i < s.size() && (s[i] == '-' || s[i] == '/' || s[i] == '.')) {
      sep = s[i++];
      int mo = 0, moDigits = 0;
      while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        mo = mo * 10 + (s[i++] - '0');
        ++moDigits;
      }
      if (moDigits >= 1 && moDigits <= 2 && i < s.size() && s[i] == sep) {
        ++i;
        int dy = 0, dyDigits = 0;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
          dy = dy * 10 + (s[i++] - '0');
          ++dyDigits;
        }
        if (dyDigits >= 1 && dyDigits <= 2 && i == s.size()) {
          y = yr;
          m = mo;
          d = dy;
          parsed = true;
        }
      }
    }
  }

  // Format 2: YYYY年M月D日
  if (!parsed) {
    const size_t pY = s.find("\xE5\xB9\xB4");
    const size_t pM = (pY != std::string::npos) ? s.find("\xE6\x9C\x88", pY + 3) : std::string::npos;
    const size_t pD = (pM != std::string::npos) ? s.find("\xE6\x97\xA5", pM + 3) : std::string::npos;
    if (pY == 4 && pM != std::string::npos && pD != std::string::npos && pD + 3 == s.size()) {
      auto parseUint = [&](size_t a, size_t b, int& val) -> bool {
        if (a >= b || b - a > 4) return false;
        val = 0;
        for (size_t k = a; k < b; ++k) {
          if (s[k] < '0' || s[k] > '9') return false;
          val = val * 10 + (s[k] - '0');
        }
        return true;
      };
      if (parseUint(0, pY, y) && parseUint(pY + 3, pM, m) && parseUint(pM + 3, pD, d)) {
        parsed = true;
      }
    }
  }

  if (!parsed || y < 1900 || y > 2199 || m < 1 || m > 12) return false;
  static const int kDaysInMonth[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const int maxDay = (m == 2 && isLeapYear(y)) ? 29 : kDaysInMonth[m - 1];
  if (d < 1 || d > maxDay) return false;

  int64_t serial = daysFromCivil(y, m, d) - daysFromCivil(1899, 12, 30);
  if (y == 1900 && m <= 2) --serial;
  if (serial < 1) return false;
  serialOut = static_cast<double>(serial);
  if (outY) *outY = y;
  if (outM) *outM = m;
  if (outD) *outD = d;
  return true;
}

inline bool isLikelyIdentifierCode(const std::string& s, std::string& why) {
  if (s.empty()) return false;
  // 18-char Chinese national ID (17 digits + digit or X/x)
  if (s.size() == 18) {
    bool ok17 = true;
    for (size_t i = 0; i < 17; ++i) {
      if (s[i] < '0' || s[i] > '9') {
        ok17 = false;
        break;
      }
    }
    const char last = s[17];
    if (ok17 && ((last >= '0' && last <= '9') || last == 'X' || last == 'x')) {
      why = "id_18char";
      return true;
    }
  }
  // Pure digits: check leading zero, 11-digit mobile, or >=12-digit card/account/invoice number
  bool allDigits = true;
  for (char ch : s) {
    if (ch < '0' || ch > '9') {
      allDigits = false;
      break;
    }
  }
  if (!allDigits) return false;
  if (s.size() >= 2 && s[0] == '0') {
    why = "leading_zero_code";
    return true;
  }
  if (s.size() == 11 && s[0] == '1' && s[1] >= '3' && s[1] <= '9') {
    why = "cn_mobile_11digit";
    return true;
  }
  if (s.size() >= 12) {
    why = (s.size() > 15) ? "exceeds_excel_15digit_precision" : "long_identifier_12plus";
    return true;
  }
  return false;
}

// Validates standard thousands grouping: 1..3 leading digits followed by groups of exactly 3 digits.
inline bool hasValidCommaGrouping(const std::string& intPart) {
  if (intPart.find(',') == std::string::npos) return true;
  size_t pos = 0;
  bool first = true;
  while (pos < intPart.size()) {
    size_t comma = intPart.find(',', pos);
    size_t end = (comma == std::string::npos) ? intPart.size() : comma;
    size_t len = end - pos;
    if (first) {
      if (len < 1 || len > 3) return false;
      first = false;
    } else {
      if (len != 3) return false;
    }
    for (size_t i = pos; i < end; ++i) {
      if (intPart[i] < '0' || intPart[i] > '9') return false;
    }
    if (comma == std::string::npos) break;
    pos = comma + 1;
    if (pos == intPart.size()) return false;  // trailing comma
  }
  return true;
}

inline CellValueLayers parseFinancialCell(const std::string& raw, bool forceText = false) {
  CellValueLayers out;
  out.rawText = raw;
  std::string s = trimAsciiSpaces(raw);
  if (s.empty()) {
    out.kind = SemanticKind::Empty;
    out.reason = "empty";
    return out;
  }
  if (isPlaceholderDash(s)) {
    out.kind = SemanticKind::PlaceholderDash;
    out.reason = "placeholder_dash";
    return out;
  }
  if (isAmbiguousShortDate(s)) {
    out.kind = SemanticKind::Ambiguous;
    out.reason = "ambiguous_short_date";
    return out;
  }

  // Identifiers / leading-zero / long codes before any numeric coercion
  std::string idWhy;
  if (isLikelyIdentifierCode(s, idWhy)) {
    out.kind = SemanticKind::Identifier;
    out.reason = idWhy;
    out.exportAsNumber = false;
    return out;
  }

  // Unambiguous ISO / Chinese dates
  double serialDate = 0.0;
  if (tryParseUnambiguousDate(s, serialDate)) {
    out.kind = SemanticKind::Date;
    out.isDate = true;
    out.numericValue = serialDate;
    out.exportAsNumber = !forceText;
    out.reason = forceText ? "explicit_user_text" : "unambiguous_date";
    return out;
  }

  auto stripLeadingCurrency = [&](std::string& str) -> bool {
    if (out.currency != CurrencyKind::None) return false;
    if (str.rfind("US$", 0) == 0 || str.rfind("us$", 0) == 0 || str.rfind("USD", 0) == 0) {
      str.erase(0, 3);
      out.currency = CurrencyKind::Usd;
      return true;
    }
    if (str.rfind("HK$", 0) == 0 || str.rfind("hk$", 0) == 0 || str.rfind("HKD", 0) == 0) {
      str.erase(0, 3);
      out.currency = CurrencyKind::Hkd;
      return true;
    }
    if (str.rfind("RMB", 0) == 0 || str.rfind("CNY", 0) == 0) {
      str.erase(0, 3);
      out.currency = CurrencyKind::Cny;
      return true;
    }
    if (str.rfind("EUR", 0) == 0) {
      str.erase(0, 3);
      out.currency = CurrencyKind::Eur;
      return true;
    }
    if (str.rfind("GBP", 0) == 0) {
      str.erase(0, 3);
      out.currency = CurrencyKind::Gbp;
      return true;
    }
    if (str.rfind("\xC2\xA5", 0) == 0) {  // ¥
      str.erase(0, 2);
      out.currency = CurrencyKind::Cny;
      return true;
    }
    if (str.rfind("\xEF\xBF\xA5", 0) == 0) {  // ￥
      str.erase(0, 3);
      out.currency = CurrencyKind::Cny;
      return true;
    }
    if (str.rfind("\xE2\x82\xAC", 0) == 0) {  // €
      str.erase(0, 3);
      out.currency = CurrencyKind::Eur;
      return true;
    }
    if (str.rfind("\xC2\xA3", 0) == 0) {  // £
      str.erase(0, 2);
      out.currency = CurrencyKind::Gbp;
      return true;
    }
    if (!str.empty() && str[0] == '$') {
      str.erase(0, 1);
      out.currency = CurrencyKind::Usd;
      return true;
    }
    return false;
  };

  auto trimLead = [](std::string& str) {
    while (!str.empty() && (str[0] == ' ' || str[0] == '\t')) str.erase(0, 1);
  };
  auto trimTrail = [](std::string& str) {
    while (!str.empty() && (str.back() == ' ' || str.back() == '\t')) str.pop_back();
  };

  // Normalize leading Unicode minus U+2212 (\xE2\x88\x92) or fullwidth minus (\xEF\xBC\x8D)
  auto consumeSign = [&](std::string& str) -> char {
    if (str.empty()) return 0;
    if (str[0] == '+' || str[0] == '-') {
      char c = str[0];
      str.erase(0, 1);
      return c;
    }
    if (str.rfind("\xE2\x88\x92", 0) == 0 || str.rfind("\xEF\xBC\x8D", 0) == 0) {
      str.erase(0, 3);
      return '-';
    }
    return 0;
  };

  std::string work = s;
  char leadingSign = consumeSign(work);
  trimLead(work);
  stripLeadingCurrency(work);
  trimLead(work);

  // Accounting bracketed negative: "(1,234.50)", "$(1,234.50)", "($1,234.50)"
  if (leadingSign == 0 && work.size() >= 3 && work.front() == '(' && work.back() == ')') {
    std::string inner = work.substr(1, work.size() - 2);
    trimLead(inner);
    trimTrail(inner);
    if (!inner.empty() && inner[0] != '+' && inner[0] != '-') {
      stripLeadingCurrency(inner);
      trimLead(inner);
      work = std::move(inner);
      leadingSign = '-';
      out.isAccountingNeg = true;
    }
  }
  if (work.empty()) {
    out.kind = SemanticKind::Text;
    out.reason = "non_numeric";
    return out;
  }

  // Trailing Chinese scale units: 万元 / 亿元 / 万 / 亿 / 元 (preserve scale! never silently drop!)
  auto stripSuffix = [&](const char* suf) -> bool {
    const size_t slen = std::char_traits<char>::length(suf);
    if (work.size() > slen && work.compare(work.size() - slen, slen, suf) == 0) {
      work.erase(work.size() - slen);
      trimTrail(work);
      return true;
    }
    return false;
  };
  if (stripSuffix("\xE4\xB8\x87\xE5\x85\x83") || stripSuffix("\xE4\xB8\x87")) {  // 万元 / 万
    out.unitScale = UnitScale::WanYuan;
  } else if (stripSuffix("\xE4\xBA\xBF\xE5\x85\x83") || stripSuffix("\xE4\xBA\xBF")) {  // 亿元 / 亿
    out.unitScale = UnitScale::YiYuan;
  } else if (stripSuffix("\xE5\x85\x83")) {  // 元
    out.unitScale = UnitScale::Yuan;
  }

  if (out.unitScale == UnitScale::None && !work.empty() && work.back() == '%') {
    out.isPercent = true;
    work.pop_back();
    trimTrail(work);
  }
  if (work.empty()) {
    out.kind = SemanticKind::Text;
    out.reason = "non_numeric";
    return out;
  }

  if (leadingSign == 0) {
    leadingSign = consumeSign(work);
    trimLead(work);
  }
  if (work.empty()) {
    out.kind = SemanticKind::Text;
    out.reason = "non_numeric";
    return out;
  }

  // Check European decimal / malformed separator patterns like "1.234,56" or "1,234,56"
  const size_t firstDot = work.find('.');
  const size_t lastDot = work.rfind('.');
  const size_t firstComma = work.find(',');
  const size_t lastComma = work.rfind(',');

  if (firstDot != std::string::npos && lastComma != std::string::npos && lastComma > firstDot) {
    // e.g. "1.234,56" -> ambiguous European locale; do not guess!
    out.kind = SemanticKind::Ambiguous;
    out.reason = "european_decimal_ambiguous";
    return out;
  }
  if (firstDot != lastDot) {
    // Multiple dots (e.g. IP / version / European thousands "1.234.567")
    out.kind = SemanticKind::Ambiguous;
    out.reason = "multiple_dots_ambiguous";
    return out;
  }

  std::string intPart = (firstDot == std::string::npos) ? work : work.substr(0, firstDot);
  std::string fracPart = (firstDot == std::string::npos) ? std::string{} : work.substr(firstDot + 1);

  if (fracPart.find(',') != std::string::npos) {
    out.kind = SemanticKind::Ambiguous;
    out.reason = "comma_after_decimal_ambiguous";
    return out;
  }
  if (firstComma != std::string::npos) {
    if (!hasValidCommaGrouping(intPart)) {
      out.kind = SemanticKind::Ambiguous;
      out.reason = "invalid_thousands_grouping";
      return out;
    }
    out.hasThousandsSep = true;
  }

  // Strip valid thousands commas from intPart and check digits
  std::string cleanInt;
  cleanInt.reserve(intPart.size());
  for (char ch : intPart) {
    if (ch == ',') continue;
    if (ch < '0' || ch > '9') {
      out.kind = SemanticKind::Text;
      out.reason = "non_numeric_char";
      return out;
    }
    cleanInt.push_back(ch);
  }
  for (char ch : fracPart) {
    if (ch < '0' || ch > '9') {
      out.kind = SemanticKind::Text;
      out.reason = "non_numeric_char";
      return out;
    }
  }
  if (cleanInt.empty() && fracPart.empty()) {
    out.kind = SemanticKind::Text;
    out.reason = "empty_digits";
    return out;
  }
  // Reject leading-zero integer codes even if wrapped with currency/sign unless "0" or "0.xx"
  if (cleanInt.size() >= 2 && cleanInt[0] == '0' && fracPart.empty() && !out.hasThousandsSep &&
      out.currency == CurrencyKind::None && !out.isPercent && out.unitScale == UnitScale::None) {
    out.kind = SemanticKind::Identifier;
    out.reason = "leading_zero_code";
    return out;
  }
  // Protect numbers with >= 12 integer digits when no formatting cues (account/card/ID numbers)
  // or > 15 total significant digits (exceeds IEEE-754 double exact integer precision)
  if ((cleanInt.size() >= 12 && !out.hasThousandsSep && out.currency == CurrencyKind::None &&
       fracPart.empty() && !out.isPercent && out.unitScale == UnitScale::None) ||
      (cleanInt.size() + fracPart.size() > 15 && out.currency == CurrencyKind::None &&
       !out.hasThousandsSep)) {
    out.kind = SemanticKind::Identifier;
    out.reason = "exceeds_safe_numeric_digits";
    return out;
  }

  std::string numStr;
  if (leadingSign == '-') numStr.push_back('-');
  numStr += cleanInt.empty() ? "0" : cleanInt;
  if (!fracPart.empty()) {
    numStr.push_back('.');
    numStr += fracPart;
  }
  char* endPtr = nullptr;
  double v = std::strtod(numStr.c_str(), &endPtr);
  if (!endPtr || *endPtr != '\0' || !std::isfinite(v)) {
    out.kind = SemanticKind::Text;
    out.reason = "strtod_failed";
    return out;
  }

  // Exact int64 fixed-point representation (up to 6 decimal places)
  if (cleanInt.size() <= 12 && fracPart.size() <= 6) {
    int64_t intVal = 0;
    for (char ch : cleanInt) intVal = intVal * 10 + (ch - '0');
    if (intVal <= kMaxSafeFixedInt) {
      int64_t fracVal = 0;
      int64_t mult = kFixedScale / 10;
      for (char ch : fracPart) {
        fracVal += (ch - '0') * mult;
        mult /= 10;
      }
      int64_t total = intVal * kFixedScale + fracVal;
      if (leadingSign == '-') total = -total;
      out.hasExactFixed = true;
      out.scaledMicros = total;
    }
  }

  out.okNumeric = true;
  out.hasDecimals = !fracPart.empty();
  out.fracDigits = static_cast<int>(fracPart.size());
  out.numericValue = out.isPercent ? (v / 100.0) : v;

  if (out.isPercent) out.kind = SemanticKind::Percent;
  else if (out.currency != CurrencyKind::None) out.kind = SemanticKind::Currency;
  else if (out.hasDecimals) out.kind = SemanticKind::Decimal;
  else out.kind = SemanticKind::Integer;

  // Chinese unit suffixes (万元/亿元/元): keep raw text on Excel export so units are NEVER silently lost!
  if (forceText) {
    out.exportAsNumber = false;
    out.reason = "explicit_user_text";
  } else if (out.unitScale != UnitScale::None) {
    out.exportAsNumber = false;
    out.reason = "preserve_chinese_unit_text";
  } else {
    out.exportAsNumber = true;
    out.reason = "validated_numeric";
  }
  return out;
}

// ---------------------------------------------------------------------------
// Strict Financial SUM Audit (exact int64 fixed-point, unit & currency safe)
// ---------------------------------------------------------------------------
enum class SumCheckStatus : uint8_t {
  Matched = 0,
  Mismatch = 1,
  SkippedMixedCurrency = 2,
  SkippedMixedUnit = 3,
  SkippedAmbiguous = 4,
};

struct FinancialSumAudit {
  int row = -1;
  int col = -1;
  SumCheckStatus status = SumCheckStatus::SkippedAmbiguous;
  double actual = 0.0;
  double expected = 0.0;
  double diff = 0.0;
  int64_t actualMicros = 0;
  int64_t expectedMicros = 0;
  int64_t diffMicros = 0;
  bool hasExactFixed = false;
  std::vector<int> operandRows;
  std::string rangeDesc;   // e.g. "C2:C10" or "C5+C10"
  std::string formula;     // populated ONLY when status == Matched and range is unambiguous
  std::string detail;      // human-readable audit note
};

inline bool isTotalLabel(const std::string& raw, bool* isGrandOut = nullptr) {
  if (isGrandOut) *isGrandOut = false;
  std::string s;
  s.reserve(raw.size());
  for (unsigned char ch : raw) {
    if (ch <= ' ' || ch == ':') continue;
    if (ch >= 'A' && ch <= 'Z') s.push_back(static_cast<char>(ch - 'A' + 'a'));
    else s.push_back(static_cast<char>(ch));
  }
  if (s.size() >= 3 && s.compare(s.size() - 3, 3, "\xEF\xBC\x9A") == 0) {
    s.erase(s.size() - 3);
  }
  if (s.empty()) return false;
  auto has = [&](const char* tok) { return s.find(tok) != std::string::npos; };
  if (s == "\xE6\x80\xBB\xE8\xAE\xA1" || s == "\xE5\x90\x88\xE8\xAE\xA1" ||
      s == "\xE6\x80\xBB\xE5\x92\x8C" || s == "total" || s == "grandtotal" ||
      s == "nettotal" || s == "sum" ||
      (s.size() <= 18 && (has("\xE6\x80\xBB\xE8\xAE\xA1") || has("\xE5\x90\x88\xE8\xAE\xA1")))) {
    if (isGrandOut) *isGrandOut = true;
    return true;
  }
  if (s == "\xE5\xB0\x8F\xE8\xAE\xA1" || s == "subtotal" ||
      (s.size() <= 18 && has("\xE5\xB0\x8F\xE8\xAE\xA1")) ||
      (s.size() <= 24 && (s.rfind("total", 0) == 0 || s.rfind("subtotal", 0) == 0))) {
    return true;
  }
  return false;
}

inline bool isNonAdditiveHeader(const std::string& raw) {
  std::string s;
  s.reserve(raw.size());
  for (unsigned char ch : raw) {
    if (ch <= ' ') continue;
    if (ch >= 'A' && ch <= 'Z') s.push_back(static_cast<char>(ch - 'A' + 'a'));
    else s.push_back(static_cast<char>(ch));
  }
  static const char* kTokens[] = {
      "\xE5\xB9\xB3\xE5\x9D\x87",  // 平均
      "\xE5\x9D\x87\xE5\x80\xBC",  // 均值
      "\xE5\x8D\x95\xE4\xBB\xB7",  // 单价
      "\xE6\xAF\x94\xE7\x8E\x87",  // 比率
      "\xE6\xAF\x94\xE4\xBE\x8B",  // 比例
      "\xE5\x8D\xA0\xE6\xAF\x94",  // 占比
      "\xE5\x90\x8C\xE6\xAF\x94",  // 同比
      "\xE7\x8E\xAF\xE6\xAF\x94",  // 环比
      "\xE7\x8E\x87",              // 率
      "\xE5\xB9\xB4\xE4\xBB\xBD",  // 年份
      "\xE5\xBA\x8F\xE5\x8F\xB7",  // 序号
      "\xE7\xBC\x96\xE5\x8F\xB7",  // 编号
      "\xE4\xBD\x99\xE9\xA2\x9D",  // 余额 (balance is NOT additive!)
      "%", "avg", "mean", "rate", "ratio", "price", "year", "percent", "balance",
  };
  for (const char* tok : kTokens) {
    if (s.find(tok) != std::string::npos) return true;
  }
  return false;
}

inline std::vector<FinancialSumAudit> auditFinancialSums(
    const std::vector<std::vector<std::string>>& rows,
    const std::vector<std::vector<CellSpan>>* spans = nullptr) {
  std::vector<FinancialSumAudit> out;
  const int R = static_cast<int>(rows.size());
  if (R < 3) return out;
  int maxCols = 0;
  for (const auto& r : rows) maxCols = std::max(maxCols, static_cast<int>(r.size()));
  if (maxCols < 2) return out;

  auto isCovered = [&](int r, int c) -> bool {
    return spans && r < (int)spans->size() && c < (int)(*spans)[(size_t)r].size() &&
           (*spans)[(size_t)r][(size_t)c].anchorRow >= 0;
  };

  std::vector<std::vector<CellValueLayers>> parsed(
      (size_t)R, std::vector<CellValueLayers>((size_t)maxCols));
  std::vector<bool> isSummaryRow((size_t)R, false);
  std::vector<bool> isGrandRow((size_t)R, false);

  for (int r = 0; r < R; ++r) {
    int labelHits = 0;
    for (int c = 0; c < maxCols && c < (int)rows[(size_t)r].size(); ++c) {
      if (isCovered(r, c)) continue;
      const std::string& cell = rows[(size_t)r][(size_t)c];
      if (cell.empty()) continue;
      parsed[(size_t)r][(size_t)c] = parseFinancialCell(cell);
      if (c <= 2 && labelHits < 2 && !parsed[(size_t)r][(size_t)c].okNumeric &&
          !parsed[(size_t)r][(size_t)c].isDate) {
        ++labelHits;
        bool grand = false;
        if (isTotalLabel(cell, &grand)) {
          isSummaryRow[(size_t)r] = true;
          if (grand) isGrandRow[(size_t)r] = true;
        }
      }
    }
  }

  std::vector<bool> skipCol((size_t)maxCols, false);
  const int hdrScan = std::min(R, 3);
  for (int c = 0; c < maxCols; ++c) {
    for (int r = 0; r < hdrScan; ++r) {
      if (c < (int)rows[(size_t)r].size() && isNonAdditiveHeader(rows[(size_t)r][(size_t)c])) {
        skipCol[(size_t)c] = true;
        break;
      }
    }
  }

  auto checkUnitsConsistent = [](const CellValueLayers& target,
                                 const std::vector<const CellValueLayers*>& ops,
                                 SumCheckStatus& conflictStatus) -> bool {
    CurrencyKind seenCurr = target.currency;
    UnitScale seenUnit = target.unitScale;
    for (const CellValueLayers* op : ops) {
      if (op->currency != CurrencyKind::None) {
        if (seenCurr != CurrencyKind::None && seenCurr != op->currency) {
          conflictStatus = SumCheckStatus::SkippedMixedCurrency;
          return false;
        }
        seenCurr = op->currency;
      }
      if (op->unitScale != UnitScale::None || seenUnit != UnitScale::None) {
        if (seenUnit != op->unitScale) {
          conflictStatus = SumCheckStatus::SkippedMixedUnit;
          return false;
        }
      }
    }
    return true;
  };

  std::vector<int> prevSubtotals;
  for (int r = 2; r < R; ++r) {
    if (!isSummaryRow[(size_t)r]) continue;
    const bool grand = isGrandRow[(size_t)r];
    for (int c = 0; c < maxCols; ++c) {
      if (skipCol[(size_t)c]) continue;
      const CellValueLayers& cur = parsed[(size_t)r][(size_t)c];
      if (!cur.okNumeric || cur.isDate || cur.isPercent) continue;

      // Option 1 (grand total): sum preceding subtotal rows if >= 2 exist in col c.
      if (grand && prevSubtotals.size() >= 2) {
        std::vector<int> usedRows;
        std::vector<const CellValueLayers*> opPtrs;
        bool allFixed = cur.hasExactFixed;
        int64_t subMicros = 0;
        double subDbl = 0.0;
        for (int sr : prevSubtotals) {
          const CellValueLayers& sp = parsed[(size_t)sr][(size_t)c];
          if (sp.okNumeric && !sp.isDate && !sp.isPercent) {
            usedRows.push_back(sr);
            opPtrs.push_back(&sp);
            allFixed = allFixed && sp.hasExactFixed;
            subMicros += sp.scaledMicros;
            subDbl += sp.numericValue;
          }
        }
        if (usedRows.size() >= 2) {
          SumCheckStatus conflict = SumCheckStatus::SkippedAmbiguous;
          if (!checkUnitsConsistent(cur, opPtrs, conflict)) {
            FinancialSumAudit fa;
            fa.row = r;
            fa.col = c;
            fa.status = conflict;
            fa.actual = cur.numericValue;
            fa.operandRows = usedRows;
            fa.detail = (conflict == SumCheckStatus::SkippedMixedCurrency)
                            ? "不同币种混排，已跳过合计校验"
                            : "不同金额单位混排，已跳过合计校验";
            out.push_back(std::move(fa));
            continue;
          }
          // Tolerance: exact <= 0.01 (10000 micros) to allow 1-cent rounding without hiding real errors
          const int64_t diffM = cur.scaledMicros - subMicros;
          const bool exact = allFixed ? (std::llabs(diffM) <= 10000LL)
                                      : (std::fabs(cur.numericValue - subDbl) <=
                                         std::max(0.015, std::fabs(subDbl) * 1e-4));
          std::string expr;
          for (size_t i = 0; i < usedRows.size(); ++i) {
            if (i > 0) expr.push_back('+');
            expr += ooxml::colName(c) + std::to_string(usedRows[i] + 1);
          }
          if (exact) {
            FinancialSumAudit fa;
            fa.row = r;
            fa.col = c;
            fa.status = SumCheckStatus::Matched;
            fa.actual = cur.numericValue;
            fa.expected = allFixed ? (static_cast<double>(subMicros) / kFixedScale) : subDbl;
            fa.diff = fa.actual - fa.expected;
            fa.actualMicros = cur.scaledMicros;
            fa.expectedMicros = subMicros;
            fa.diffMicros = diffM;
            fa.hasExactFixed = allFixed;
            fa.operandRows = usedRows;
            fa.rangeDesc = expr;
            fa.formula = (cur.exportAsNumber) ? expr : "";
            fa.detail = "合计与分项小计一致 (" + expr + ")";
            out.push_back(std::move(fa));
            continue;
          }
        }
      }

      // Option 2: sum contiguous numeric detail rows directly above row r.
      std::vector<int> usedRows;
      std::vector<const CellValueLayers*> opPtrs;
      bool allFixed = cur.hasExactFixed;
      int64_t sumMicros = 0;
      double sumDbl = 0.0;
      int firstNumRow = -1;
      int lastNumRow = -1;
      bool contiguous = true;
      for (int rr = r - 1; rr >= 0; --rr) {
        if (isSummaryRow[(size_t)rr]) break;
        const CellValueLayers& p = parsed[(size_t)rr][(size_t)c];
        if (p.okNumeric && !p.isDate && !p.isPercent) {
          usedRows.push_back(rr);
          opPtrs.push_back(&p);
          allFixed = allFixed && p.hasExactFixed;
          sumMicros += p.scaledMicros;
          sumDbl += p.numericValue;
          firstNumRow = rr;
          if (lastNumRow < 0) lastNumRow = rr;
        } else if (p.kind == SemanticKind::Empty || p.kind == SemanticKind::PlaceholderDash) {
          if (rr == 0) break;
        } else {
          if (!usedRows.empty()) break;
          contiguous = false;
          break;
        }
      }
      if (usedRows.size() < 2 || firstNumRow < 0 || lastNumRow < firstNumRow) continue;
      std::reverse(usedRows.begin(), usedRows.end());

      SumCheckStatus conflict = SumCheckStatus::SkippedAmbiguous;
      if (!checkUnitsConsistent(cur, opPtrs, conflict)) {
        FinancialSumAudit fa;
        fa.row = r;
        fa.col = c;
        fa.status = conflict;
        fa.actual = cur.numericValue;
        fa.operandRows = usedRows;
        fa.detail = (conflict == SumCheckStatus::SkippedMixedCurrency)
                        ? "不同币种混排，已跳过合计校验"
                        : "不同金额单位混排，已跳过合计校验";
        out.push_back(std::move(fa));
        continue;
      }

      const int64_t diffM = cur.scaledMicros - sumMicros;
      const double expectedVal = allFixed ? (static_cast<double>(sumMicros) / kFixedScale) : sumDbl;
      const bool exact = allFixed ? (std::llabs(diffM) <= 10000LL)
                                  : (std::fabs(cur.numericValue - sumDbl) <=
                                     std::max(0.015, std::fabs(sumDbl) * 1e-4));
      const std::string rangeRef = ooxml::colName(c) + std::to_string(firstNumRow + 1) + ":" +
                                   ooxml::colName(c) + std::to_string(lastNumRow + 1);

      if (exact && contiguous) {
        FinancialSumAudit fa;
        fa.row = r;
        fa.col = c;
        fa.status = SumCheckStatus::Matched;
        fa.actual = cur.numericValue;
        fa.expected = expectedVal;
        fa.diff = cur.numericValue - expectedVal;
        fa.actualMicros = cur.scaledMicros;
        fa.expectedMicros = sumMicros;
        fa.diffMicros = diffM;
        fa.hasExactFixed = allFixed;
        fa.operandRows = usedRows;
        fa.rangeDesc = rangeRef;
        // Only emit formula when cell exports as clean Excel numeric and all operands are exportable
        bool allExportNum = cur.exportAsNumber;
        for (const CellValueLayers* op : opPtrs) allExportNum = allExportNum && op->exportAsNumber;
        fa.formula = allExportNum ? ("SUM(" + rangeRef + ")") : "";
        fa.detail = "合计与明细一致 (" + rangeRef + ")";
        out.push_back(std::move(fa));
      } else if (!exact && (std::fabs(cur.numericValue) > 1e-6 || std::fabs(expectedVal) > 1e-6)) {
        // Flag mismatch whenever total != sum of detail rows (including sign flips and large errors!)
        FinancialSumAudit fa;
        fa.row = r;
        fa.col = c;
        fa.status = SumCheckStatus::Mismatch;
        fa.actual = cur.numericValue;
        fa.expected = expectedVal;
        fa.diff = cur.numericValue - expectedVal;
        fa.actualMicros = cur.scaledMicros;
        fa.expectedMicros = sumMicros;
        fa.diffMicros = diffM;
        fa.hasExactFixed = allFixed;
        fa.operandRows = usedRows;
        fa.rangeDesc = rangeRef;
        char buf[192];
        std::snprintf(buf, sizeof(buf),
                      "合计不一致：表面=%.2f，明细(%s)汇总=%.2f，差额=%+.2f（请人工核对，未自动改值）",
                      fa.actual, rangeRef.c_str(), fa.expected, fa.diff);
        fa.detail = buf;
        out.push_back(std::move(fa));
      }
    }
    if (!grand) prevSubtotals.push_back(r);
  }
  return out;
}

// ---------------------------------------------------------------------------
// REV-04 Financial Business Rules (Running Balance, Date Order, ID/Confusion Hints)
// ---------------------------------------------------------------------------
enum class RuleWarningKind : uint8_t {
  OcrDigitConfusion = 0,     // e.g. 'O'/'I'/'l' mixed inside a mostly numeric column
  RunningBalanceMismatch = 1,
  DateOrderAnomaly = 2,
  IdLengthAnomaly = 3,
  AmbiguousValueFormat = 4,
};

struct FinancialRuleWarning {
  int row = -1;
  int col = -1;
  RuleWarningKind kind = RuleWarningKind::OcrDigitConfusion;
  std::string message;
};

inline bool containsAnyToken(const std::string& raw, std::initializer_list<const char*> toks) {
  std::string s;
  for (unsigned char ch : raw) {
    if (ch <= ' ') continue;
    if (ch >= 'A' && ch <= 'Z') s.push_back(static_cast<char>(ch - 'A' + 'a'));
    else s.push_back(static_cast<char>(ch));
  }
  for (const char* t : toks) {
    if (s.find(t) != std::string::npos) return true;
  }
  return false;
}

inline std::vector<FinancialRuleWarning> auditFinancialRules(
    const std::vector<std::vector<std::string>>& rows,
    const std::vector<std::vector<CellSpan>>* spans = nullptr) {
  std::vector<FinancialRuleWarning> warnings;
  const int R = static_cast<int>(rows.size());
  if (R < 2) return warnings;
  int maxCols = 0;
  for (const auto& r : rows) maxCols = std::max(maxCols, static_cast<int>(r.size()));
  if (maxCols <= 0) return warnings;

  auto isCovered = [&](int r, int c) -> bool {
    return spans && r < (int)spans->size() && c < (int)(*spans)[(size_t)r].size() &&
           (*spans)[(size_t)r][(size_t)c].anchorRow >= 0;
  };
  auto cellAt = [&](int r, int c) -> std::string {
    if (r < 0 || r >= R || c < 0 || c >= (int)rows[(size_t)r].size() || isCovered(r, c)) return {};
    return rows[(size_t)r][(size_t)c];
  };

  std::vector<std::vector<CellValueLayers>> parsed(
      (size_t)R, std::vector<CellValueLayers>((size_t)maxCols));
  for (int r = 0; r < R; ++r) {
    for (int c = 0; c < maxCols; ++c) {
      const std::string s = cellAt(r, c);
      if (!s.empty()) parsed[(size_t)r][(size_t)c] = parseFinancialCell(s);
    }
  }

  // Rule 1: Ambiguous formats + OCR 0/O, 1/I/l confusion inside predominantly numeric columns
  for (int c = 0; c < maxCols; ++c) {
    int numCnt = 0;
    int nonEmptyCnt = 0;
    for (int r = 1; r < R; ++r) {
      const auto& p = parsed[(size_t)r][(size_t)c];
      if (p.kind == SemanticKind::Empty || p.kind == SemanticKind::PlaceholderDash) continue;
      ++nonEmptyCnt;
      if (p.okNumeric) ++numCnt;
    }
    const bool isNumericCol = (nonEmptyCnt >= 3 && numCnt * 10 >= nonEmptyCnt * 7);
    for (int r = 1; r < R; ++r) {
      const auto& p = parsed[(size_t)r][(size_t)c];
      if (p.kind == SemanticKind::Ambiguous) {
        warnings.push_back({r, c, RuleWarningKind::AmbiguousValueFormat,
                            "格式存在歧义（已按文本保留，建议复核）：" + p.reason});
      } else if (isNumericCol && p.kind == SemanticKind::Text && !isTotalLabel(p.rawText)) {
        // Check if text mixes digits with O/o/I/l
        bool hasDigit = false, hasConfusable = false;
        for (char ch : p.rawText) {
          if (ch >= '0' && ch <= '9') hasDigit = true;
          else if (ch == 'O' || ch == 'o' || ch == 'I' || ch == 'l') hasConfusable = true;
        }
        if (hasDigit && hasConfusable) {
          warnings.push_back({r, c, RuleWarningKind::OcrDigitConfusion,
                              "数字列疑似 0/O 或 1/I/l 字符混淆，请核对原图"});
        }
      }
    }
  }

  // Rule 2: ID card / bank card length hint (ONLY when header explicitly identifies ID column)
  for (int c = 0; c < maxCols; ++c) {
    const std::string hdr = cellAt(0, c);
    if (containsAnyToken(hdr, {"\xE8\xBA\xAB\xE4\xBB\xBD\xE8\xAF\x81", "idcard"})) {  // 身份证
      for (int r = 1; r < R; ++r) {
        const std::string s = trimAsciiSpaces(cellAt(r, c));
        if (s.empty() || isPlaceholderDash(s)) continue;
        if (s.size() != 18 && s.size() != 15) {
          warnings.push_back({r, c, RuleWarningKind::IdLengthAnomaly,
                              "身份证号长度非常规（当前 " + std::to_string(s.size()) + " 位，未自动补全）"});
        }
      }
    }
  }

  // Rule 3: Running balance check (ONLY when explicit Balance + Debit/Credit or Amount columns exist,
  // consistent currency, chronological order detected, and >= 3 consecutive numeric balance rows)
  int balCol = -1, debitCol = -1, creditCol = -1, signedAmtCol = -1, dateCol = -1;
  for (int c = 0; c < maxCols; ++c) {
    const std::string h = cellAt(0, c);
    if (balCol < 0 && containsAnyToken(h, {"\xE4\xBD\x99\xE9\xA2\x9D", "balance"})) balCol = c;
    else if (debitCol < 0 && containsAnyToken(h, {"\xE6\x94\xAF\xE5\x87\xBA", "\xE5\x80\x9F\xE6\x96\xB9", "debit", "withdraw"})) debitCol = c;
    else if (creditCol < 0 && containsAnyToken(h, {"\xE6\x94\xB6\xE5\x85\xA5", "\xE8\xB4\xB7\xE6\x96\xB9", "credit", "deposit"})) creditCol = c;
    else if (signedAmtCol < 0 && containsAnyToken(h, {"\xE4\xBA\xA4\xE6\x98\x93\xE9\x87\x91\xE9\xA2\x9D", "\xE5\x8F\x91\xE7\x94\x9F\xE9\xA2\x9D", "amount"})) signedAmtCol = c;
    else if (dateCol < 0 && containsAnyToken(h, {"\xE6\x97\xA5\xE6\x9C\x9F", "\xE6\x97\xB6\xE9\x97\xB4", "date"})) dateCol = c;
  }

  // Detect chronological vs reverse-chronological order if date column exists
  bool reverseOrder = false;
  if (dateCol >= 0) {
    int asc = 0, desc = 0;
    double prevD = -1.0;
    std::vector<std::pair<int, double>> dates;
    for (int r = 1; r < R; ++r) {
      if (parsed[(size_t)r][(size_t)dateCol].isDate) {
        double d = parsed[(size_t)r][(size_t)dateCol].numericValue;
        dates.push_back({r, d});
        if (prevD > 0) {
          if (d > prevD) ++asc;
          else if (d < prevD) ++desc;
        }
        prevD = d;
      }
    }
    if (desc > asc * 2 && desc >= 2) reverseOrder = true;
    // Flag isolated date order anomaly ONLY when dominant order is clear (>= 4 transitions, >= 80% one direction)
    if (dates.size() >= 4 && (asc + desc) >= 3) {
      const bool mostlyAsc = (asc >= 3 && asc * 4 >= (asc + desc) * 3);
      const bool mostlyDesc = (desc >= 3 && desc * 4 >= (asc + desc) * 3);
      if (mostlyAsc || mostlyDesc) {
        for (size_t i = 1; i < dates.size(); ++i) {
          const bool bad = mostlyAsc ? (dates[i].second < dates[i - 1].second)
                                     : (dates[i].second > dates[i - 1].second);
          if (bad) {
            warnings.push_back({dates[i].first, dateCol, RuleWarningKind::DateOrderAnomaly,
                                "交易日期顺序与主序列不一致，请复核是否串行或识错"});
          }
        }
      }
    }
  }

  // Check running balance only on ascending statements with uniform currency and >= 3 transitions
  if (balCol >= 0 && !reverseOrder && (signedAmtCol >= 0 || (debitCol >= 0 && creditCol >= 0))) {
    int prevRow = -1;
    CurrencyKind balCurr = CurrencyKind::None;
    bool mixedCurr = false;
    int validSteps = 0;
    std::vector<FinancialRuleWarning> pendingBalWarns;
    for (int r = 1; r < R; ++r) {
      if (isTotalLabel(cellAt(r, 0))) break;
      const auto& bp = parsed[(size_t)r][(size_t)balCol];
      if (!bp.okNumeric || !bp.hasExactFixed) {
        prevRow = -1;
        continue;
      }
      if (bp.currency != CurrencyKind::None) {
        if (balCurr != CurrencyKind::None && balCurr != bp.currency) {
          mixedCurr = true;
          break;
        }
        balCurr = bp.currency;
      }
      if (prevRow >= 0) {
        const auto& prevBp = parsed[(size_t)prevRow][(size_t)balCol];
        int64_t deltaM = 0;
        bool haveDelta = false;
        if (debitCol >= 0 && creditCol >= 0) {
          const auto& dp = parsed[(size_t)r][(size_t)debitCol];
          const auto& cp = parsed[(size_t)r][(size_t)creditCol];
          if ((dp.okNumeric && dp.hasExactFixed) || (cp.okNumeric && cp.hasExactFixed)) {
            int64_t dM = (dp.okNumeric && dp.hasExactFixed) ? std::llabs(dp.scaledMicros) : 0;
            int64_t cM = (cp.okNumeric && cp.hasExactFixed) ? std::llabs(cp.scaledMicros) : 0;
            deltaM = cM - dM;
            haveDelta = true;
          }
        } else if (signedAmtCol >= 0) {
          const auto& ap = parsed[(size_t)r][(size_t)signedAmtCol];
          if (ap.okNumeric && ap.hasExactFixed) {
            deltaM = ap.scaledMicros;
            haveDelta = true;
          }
        }
        if (haveDelta) {
          ++validSteps;
          const int64_t expectedBal = prevBp.scaledMicros + deltaM;
          if (std::llabs(bp.scaledMicros - expectedBal) > 10000LL) {
            char buf[160];
            std::snprintf(buf, sizeof(buf),
                          "余额滚动校验异常：上行余额+本期发生额=%.2f，当前余额=%.2f",
                          static_cast<double>(expectedBal) / kFixedScale,
                          static_cast<double>(bp.scaledMicros) / kFixedScale);
            pendingBalWarns.push_back({r, balCol, RuleWarningKind::RunningBalanceMismatch, buf});
          }
        }
      }
      prevRow = r;
    }
    // Only emit running-balance warnings if currency is consistent and at least half of steps matched
    // (guards against misclassified column sign conventions or reverse-order statements without dates)
    if (!mixedCurr && validSteps >= 2 &&
        static_cast<int>(pendingBalWarns.size()) * 2 <= validSteps) {
      for (auto& w : pendingBalWarns) warnings.push_back(std::move(w));
    }
  }

  return warnings;
}

}  // namespace fin
}  // namespace tr
