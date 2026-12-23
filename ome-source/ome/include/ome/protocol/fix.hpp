#pragma once
// FIX 4.4 tag=value codec. Transport-free: it turns bytes into messages and
// back, and knows nothing about sessions or orders. See docs/protocols/fix.md.
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace ome::fix {
constexpr char kSoh = '\x01';
constexpr std::string_view kBeginString = "FIX.4.4";
// "8=FIX.4.4<SOH>9=": every message starts with these bytes.
constexpr std::string_view kPrefix = "8=FIX.4.4\x01" "9=";
// Bodies longer than this are treated as garbled so a hostile peer cannot make
// the reader buffer without bound.
constexpr std::size_t kMaxBodyLength = 4096;

namespace tag {
constexpr int Account = 1;
constexpr int AvgPx = 6;
constexpr int BeginSeqNo = 7;
constexpr int BeginString = 8;
constexpr int BodyLength = 9;
constexpr int CheckSum = 10;
constexpr int ClOrdID = 11;
constexpr int CumQty = 14;
constexpr int EndSeqNo = 16;
constexpr int ExecID = 17;
constexpr int LastPx = 31;
constexpr int LastQty = 32;
constexpr int MsgSeqNum = 34;
constexpr int MsgType = 35;
constexpr int NewSeqNo = 36;
constexpr int OrderID = 37;
constexpr int OrderQty = 38;
constexpr int OrdStatus = 39;
constexpr int OrdType = 40;
constexpr int OrigClOrdID = 41;
constexpr int PossDupFlag = 43;
constexpr int Price = 44;
constexpr int RefSeqNum = 45;
constexpr int SenderCompID = 49;
constexpr int SendingTime = 52;
constexpr int Side = 54;
constexpr int Symbol = 55;
constexpr int TargetCompID = 56;
constexpr int Text = 58;
constexpr int TimeInForce = 59;
constexpr int TransactTime = 60;
constexpr int PossResend = 97;
constexpr int EncryptMethod = 98;
constexpr int CxlRejReason = 102;
constexpr int OrdRejReason = 103;
constexpr int HeartBtInt = 108;
constexpr int MaxFloor = 111;
constexpr int TestReqID = 112;
constexpr int OrigSendingTime = 122;
constexpr int GapFillFlag = 123;
constexpr int ResetSeqNumFlag = 141;
constexpr int ExecType = 150;
constexpr int LeavesQty = 151;
constexpr int RefTagID = 371;
constexpr int RefMsgType = 372;
constexpr int SessionRejectReason = 373;
constexpr int CxlRejResponseTo = 434;
// User-defined (5000-9999): self-trade prevention, 0 none, 1 cancel newest,
// 2 cancel oldest. FIX 4.4 has no standard tag for it.
constexpr int SelfTradePrevention = 5001;
}  // namespace tag

namespace msg {
constexpr std::string_view Heartbeat = "0";
constexpr std::string_view TestRequest = "1";
constexpr std::string_view ResendRequest = "2";
constexpr std::string_view Reject = "3";
constexpr std::string_view SequenceReset = "4";
constexpr std::string_view Logout = "5";
constexpr std::string_view ExecutionReport = "8";
constexpr std::string_view OrderCancelReject = "9";
constexpr std::string_view Logon = "A";
constexpr std::string_view NewOrderSingle = "D";
constexpr std::string_view OrderCancelRequest = "F";
constexpr std::string_view OrderCancelReplaceRequest = "G";
// Session-level messages: never resent, replaced by a gap fill instead.
constexpr bool is_admin(std::string_view type) {
  return type.size() == 1 && std::string_view("012345A").find(type[0]) != std::string_view::npos;
}
}  // namespace msg

struct Field {
  int tag{};
  std::string value;
  bool operator==(const Field&) const = default;
};

// An ordered list of fields without BeginString, BodyLength and CheckSum,
// which the codec computes. Duplicate tags are kept (repeating groups are not
// interpreted); find() and get() return the first occurrence.
class Message {
 public:
  Message() = default;
  explicit Message(std::string_view type) { set(tag::MsgType, std::string(type)); }

  [[nodiscard]] std::string_view type() const { return get(tag::MsgType).value_or(""); }
  [[nodiscard]] const std::vector<Field>& fields() const { return fields_; }
  [[nodiscard]] bool has(int t) const { return find(t) != nullptr; }
  [[nodiscard]] const std::string* find(int t) const {
    auto it = std::ranges::find(fields_, t, &Field::tag);
    return it == fields_.end() ? nullptr : &it->value;
  }
  [[nodiscard]] std::optional<std::string_view> get(int t) const {
    if (const auto* v = find(t)) return std::string_view(*v);
    return std::nullopt;
  }
  // Integers are plain decimal: an optional '-' for signed types and digits,
  // nothing else. Anything else, including overflow, is nullopt.
  template <class T>
    requires std::is_integral_v<T>
  [[nodiscard]] std::optional<T> get_int(int t) const {
    const auto* v = find(t);
    if (!v || v->empty() || v->front() == '+') return std::nullopt;
    T out{};
    auto [end, ec] = std::from_chars(v->data(), v->data() + v->size(), out);
    if (ec != std::errc{} || end != v->data() + v->size()) return std::nullopt;
    return out;
  }
  [[nodiscard]] bool flag(int t) const { return get(t) == "Y"; }

  // Replaces the first occurrence, or appends.
  Message& set(int t, std::string value) {
    if (auto it = std::ranges::find(fields_, t, &Field::tag); it != fields_.end())
      it->value = std::move(value);
    else
      fields_.push_back({t, std::move(value)});
    return *this;
  }
  Message& set(int t, std::string_view value) { return set(t, std::string(value)); }
  Message& set(int t, const char* value) { return set(t, std::string(value)); }
  Message& set(int t, char value) { return set(t, std::string(1, value)); }
  template <class T>
    requires(std::is_integral_v<T> && !std::is_same_v<T, char> && !std::is_same_v<T, bool>)
  Message& set(int t, T value) {
    return set(t, std::to_string(value));
  }
  Message& set(int t, bool value) { return set(t, value ? 'Y' : 'N'); }
  Message& add(int t, std::string value) {
    fields_.push_back({t, std::move(value)});
    return *this;
  }
  void reserve(std::size_t n) { fields_.reserve(n); }
  Message& erase(int t) {
    std::erase_if(fields_, [t](const Field& f) { return f.tag == t; });
    return *this;
  }
  bool operator==(const Message&) const = default;

 private:
  std::vector<Field> fields_;
};

namespace detail {
inline unsigned checksum(std::string_view bytes) {
  unsigned sum = 0;
  for (char c : bytes) sum += static_cast<unsigned char>(c);
  return sum % 256;
}
// Header fields after MsgType, in the order they are written.
constexpr int kHeaderOrder[] = {tag::SenderCompID, tag::TargetCompID, tag::MsgSeqNum,
                                tag::PossDupFlag,  tag::SendingTime,  tag::OrigSendingTime};
inline bool is_header(int t) { return std::ranges::find(kHeaderOrder, t) != std::end(kHeaderOrder); }
inline bool valid_value(std::string_view v) {
  return !v.empty() && v.find(kSoh) == std::string_view::npos;
}
}  // namespace detail

// Writes MsgType, the standard header fields in a fixed order, then the body
// in insertion order. Throws std::invalid_argument for a message without a
// type, a reserved tag or a value that is empty or contains SOH.
[[nodiscard]] inline std::string serialize(const Message& m) {
  if (m.type().empty()) throw std::invalid_argument("FIX message without MsgType");
  std::string body;
  body.reserve(256);
  auto put = [&](const Field& f) {
    if (f.tag <= 0 || !detail::valid_value(f.value))
      throw std::invalid_argument("FIX field " + std::to_string(f.tag) + " is not encodable");
    body += std::to_string(f.tag);
    body += '=';
    body += f.value;
    body += kSoh;
  };
  put({tag::MsgType, std::string(m.type())});
  for (int t : detail::kHeaderOrder)
    for (const auto& f : m.fields())
      if (f.tag == t) put(f);
  for (const auto& f : m.fields()) {
    if (f.tag == tag::BeginString || f.tag == tag::BodyLength || f.tag == tag::CheckSum)
      throw std::invalid_argument("FIX codec computes tags 8, 9 and 10");
    if (f.tag != tag::MsgType && !detail::is_header(f.tag)) put(f);
  }
  std::string out = "8=";
  out += kBeginString;
  out += kSoh;
  out += "9=";
  out += std::to_string(body.size());
  out += kSoh;
  out += body;
  char sum[8];
  const unsigned value = detail::checksum(out);
  sum[0] = '1';
  sum[1] = '0';
  sum[2] = '=';
  sum[3] = static_cast<char>('0' + value / 100);
  sum[4] = static_cast<char>('0' + value / 10 % 10);
  sum[5] = static_cast<char>('0' + value % 10);
  sum[6] = kSoh;
  out.append(sum, 7);
  return out;
}

enum class Status : std::uint8_t {
  Ok,          // `message` holds one complete, verified message.
  Incomplete,  // Need more bytes; nothing consumed.
  Garbled      // Discard `consumed` bytes. FIX says garbled input is ignored
               // without incrementing the expected sequence number.
};
struct Parsed {
  Status status{};
  std::size_t consumed{};
  Message message;
  std::string error;
};

namespace detail {
// Where the next message could start: the next full prefix after `from`, or
// the start of a trailing partial prefix, or the end of the buffer.
inline std::size_t resync(std::string_view s, std::size_t from) {
  if (auto pos = s.find(kPrefix, from); pos != std::string_view::npos) return pos;
  for (std::size_t keep = std::min(kPrefix.size() - 1, s.size() - std::min(from, s.size()));
       keep > 0; --keep)
    if (kPrefix.starts_with(s.substr(s.size() - keep))) return s.size() - keep;
  return s.size();
}
inline Parsed garbled(std::string_view s, std::size_t from, std::string error) {
  return {Status::Garbled, std::max<std::size_t>(1, resync(s, from)), {}, std::move(error)};
}
}  // namespace detail

// Extracts the first message from the front of a byte stream.
[[nodiscard]] inline Parsed parse(std::string_view s) {
  using detail::garbled;
  if (s.size() < kPrefix.size())
    return kPrefix.starts_with(s) ? Parsed{Status::Incomplete, 0, {}, {}}
                                  : garbled(s, 1, "bad BeginString");
  if (!s.starts_with(kPrefix)) return garbled(s, 1, "bad BeginString");
  // BodyLength: 1-4 digits, no leading zero.
  std::size_t pos = kPrefix.size();
  const auto soh = s.find(kSoh, pos);
  if (soh == std::string_view::npos)
    return s.size() - pos > 4 ? garbled(s, 1, "bad BodyLength") : Parsed{Status::Incomplete, 0, {}, {}};
  std::size_t length = 0;
  auto digits = s.substr(pos, soh - pos);
  auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), length);
  if (digits.empty() || digits.size() > 4 || digits.front() == '0' || ec != std::errc{} ||
      end != digits.data() + digits.size() || length > kMaxBodyLength)
    return garbled(s, 1, "bad BodyLength");
  const std::size_t body_start = soh + 1;
  const std::size_t total = body_start + length + 7;  // "10=NNN<SOH>"
  if (s.size() < total) return {Status::Incomplete, 0, {}, {}};
  const auto body = s.substr(body_start, length);
  const auto trailer = s.substr(body_start + length, 7);
  if (!trailer.starts_with("10=") || trailer[6] != kSoh || !body.ends_with(kSoh) ||
      !std::all_of(trailer.begin() + 3, trailer.begin() + 6,
                   [](char c) { return c >= '0' && c <= '9'; }))
    return garbled(s, 1, "bad BodyLength or CheckSum field");
  const unsigned expected = (trailer[3] - '0') * 100 + (trailer[4] - '0') * 10 + (trailer[5] - '0');
  if (detail::checksum(s.substr(0, body_start + length)) != expected)
    return garbled(s, total, "CheckSum mismatch");

  Parsed out{Status::Ok, total, {}, {}};
  // One allocation for the field list, filled in place.
  out.message.reserve(static_cast<std::size_t>(std::ranges::count(body, kSoh)));
  for (std::size_t at = 0; at < body.size();) {
    const auto next = body.find(kSoh, at);
    const auto item = body.substr(at, next - at);
    at = next + 1;
    const auto eq = item.find('=');
    int t = 0;
    auto [tend, tec] = std::from_chars(item.data(), item.data() + std::min(eq, item.size()), t);
    if (eq == std::string_view::npos || eq == 0 || item[0] == '0' || tec != std::errc{} ||
        tend != item.data() + eq || t <= 0 || eq + 1 == item.size())
      return garbled(s, total, "malformed field");
    if (t == tag::BeginString || t == tag::BodyLength || t == tag::CheckSum)
      return garbled(s, total, "misplaced standard field");
    if (out.message.fields().empty() && t != tag::MsgType)
      return garbled(s, total, "MsgType must be the third field");
    out.message.add(t, std::string(item.substr(eq + 1)));
  }
  return out;
}

// Readable form for logs and test failures: SOH shown as '|'.
[[nodiscard]] inline std::string printable(std::string_view wire) {
  std::string out(wire);
  std::ranges::replace(out, kSoh, '|');
  return out;
}
// Inverse of printable(), for writing fixtures.
[[nodiscard]] inline std::string from_printable(std::string_view text) {
  std::string out(text);
  std::ranges::replace(out, '|', kSoh);
  return out;
}

// UTCTimestamp with milliseconds: YYYYMMDD-HH:MM:SS.sss
[[nodiscard]] inline std::string utc_timestamp(std::chrono::system_clock::time_point t) {
  using namespace std::chrono;
  const auto ms = time_point_cast<milliseconds>(t);
  const auto day = floor<days>(ms);
  const year_month_day ymd{day};
  const hh_mm_ss hms{ms - day};
  char buf[32];
  auto two = [](char* p, unsigned v) {
    p[0] = static_cast<char>('0' + v / 10 % 10);
    p[1] = static_cast<char>('0' + v % 10);
  };
  const int y = static_cast<int>(ymd.year());
  buf[0] = static_cast<char>('0' + y / 1000 % 10);
  buf[1] = static_cast<char>('0' + y / 100 % 10);
  two(buf + 2, static_cast<unsigned>(y % 100));
  two(buf + 4, static_cast<unsigned>(ymd.month()));
  two(buf + 6, static_cast<unsigned>(ymd.day()));
  buf[8] = '-';
  two(buf + 9, static_cast<unsigned>(hms.hours().count()));
  buf[11] = ':';
  two(buf + 12, static_cast<unsigned>(hms.minutes().count()));
  buf[14] = ':';
  two(buf + 15, static_cast<unsigned>(hms.seconds().count()));
  buf[17] = '.';
  const auto milli = static_cast<unsigned>(hms.subseconds().count());
  buf[18] = static_cast<char>('0' + milli / 100);
  two(buf + 19, milli % 100);
  return std::string(buf, 21);
}
}  // namespace ome::fix
