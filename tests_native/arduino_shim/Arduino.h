#pragma once
// Host-native stand-in for the bits of Arduino.h / WString that nhos_core's
// JsonUtils and OtaManifest use, so they can be unit tested off-target. Only
// what those files need. length() is unsigned, as on the target; JsonUtils
// compares it with both int and size_t, so build it with -Wno-sign-compare.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>

class String {
 public:
  String() = default;
  String(const char* s) : s_(s ? s : "") {}
  String(const std::string& s) : s_(s) {}
  String(char c) : s_(1, c) {}
  String(int v) : s_(std::to_string(v)) {}
  String(unsigned int v) : s_(std::to_string(v)) {}
  String(long v) : s_(std::to_string(v)) {}
  String(unsigned long v) : s_(std::to_string(v)) {}
  String(long long v) : s_(std::to_string(v)) {}
  String(unsigned long long v) : s_(std::to_string(v)) {}
  String(float v) : s_(std::to_string(v)) {}
  String(double v) : s_(std::to_string(v)) {}

  unsigned int length() const { return static_cast<unsigned int>(s_.size()); }
  bool isEmpty() const { return s_.empty(); }
  const char* c_str() const { return s_.c_str(); }
  char charAt(int i) const { return i >= 0 && static_cast<unsigned int>(i) < length() ? s_[static_cast<size_t>(i)] : '\0'; }
  bool reserve(unsigned int n) { s_.reserve(n); return true; }
  String substring(int from) const { return substring(from, static_cast<int>(length())); }
  String substring(int from, int to) const {
    if (from > to) { const int t = from; from = to; to = t; }
    if (from < 0) from = 0;
    if (to > static_cast<int>(length())) to = static_cast<int>(length());
    if (from >= to) return String();
    return String(s_.substr(static_cast<size_t>(from), static_cast<size_t>(to - from)));
  }
  int indexOf(char c, int from = 0) const {
    const size_t p = s_.find(c, static_cast<size_t>(from < 0 ? 0 : from));
    return p == std::string::npos ? -1 : static_cast<int>(p);
  }
  int indexOf(const String& t, int from = 0) const {
    const size_t p = s_.find(t.s_, static_cast<size_t>(from < 0 ? 0 : from));
    return p == std::string::npos ? -1 : static_cast<int>(p);
  }
  long toInt() const { return std::strtol(s_.c_str(), nullptr, 10); }
  void trim() {
    const char* ws = " \t\r\n\f\v";
    const size_t b = s_.find_first_not_of(ws);
    if (b == std::string::npos) { s_.clear(); return; }
    s_ = s_.substr(b, s_.find_last_not_of(ws) - b + 1);
  }

  String& operator+=(const String& o) { s_ += o.s_; return *this; }
  String& operator+=(const char* o) { s_ += o ? o : ""; return *this; }
  String& operator+=(char c) { s_ += c; return *this; }
  friend String operator+(String a, const String& b) { a += b; return a; }
  friend String operator+(String a, const char* b) { a += b; return a; }
  friend String operator+(const char* a, const String& b) { return String(a) + b; }
  bool operator==(const String& o) const { return s_ == o.s_; }
  bool operator==(const char* o) const { return s_ == (o ? o : ""); }
  bool operator!=(const String& o) const { return s_ != o.s_; }
  bool operator!=(const char* o) const { return !(*this == o); }

 private:
  std::string s_;
};
