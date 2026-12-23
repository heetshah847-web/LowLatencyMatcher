#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
struct Samples {
  std::vector<double> raw;
  std::optional<double> median, cv, stddev;

  double value() const {
    if (median) return *median;
    if (raw.empty()) throw std::runtime_error("missing median or raw iterations");
    auto times = raw;
    std::sort(times.begin(), times.end());
    const auto middle = times.size() / 2;
    return (times[middle] + times[(times.size() - 1) / 2]) / 2;
  }
};

// Limited to the flat records written by the Google Benchmark JSON reporter.
// Ignore context and extra counters. Quoted labels may contain punctuation.
class Report {
 public:
  explicit Report(std::string_view data) : data_(data) {}
  std::map<std::string, Samples> parse() {
    const auto pos = data_.find("\"benchmarks\"");
    if (pos == data_.npos) throw std::runtime_error("missing benchmarks");
    data_.remove_prefix(pos + 12);
    require(':');
    require('[');
    std::map<std::string, Samples> out;
    do {
      require('{');
      std::map<std::string, std::string> fields;
      do {
        auto key = quoted();
        require(':');
        trim();
        if (data_.starts_with('"'))
          fields[key] = quoted();
        else {
          auto end = data_.find_first_of(",} \r\n\t");
          if (end == data_.npos) throw std::runtime_error("truncated value");
          fields[key] = data_.substr(0, end);
          data_.remove_prefix(end);
        }
      } while (consume(','));
      require('}');
      if (fields["error_occurred"] == "true" || !fields.contains("cpu_time")) continue;
      const auto& name = fields.contains("run_name") ? fields["run_name"] : fields["name"];
      if (name.empty()) throw std::runtime_error("missing name");
      const auto& metric = fields["aggregate_name"];
      const auto& value = fields["cpu_time"];
      double n = 0;
      auto result = std::from_chars(value.data(), value.data() + value.size(), n);
      if (result.ec != std::errc{} || result.ptr != value.data() + value.size() ||
          !std::isfinite(n))
        throw std::runtime_error("invalid cpu_time for " + name);
      if (metric == "cv") {
        out[name].cv = n * 100;
        continue;
      }
      const auto& unit = fields["time_unit"];
      if (unit == "us")
        n *= 1e3;
      else if (unit == "ms")
        n *= 1e6;
      else if (unit == "s")
        n *= 1e9;
      else if (unit != "ns")
        throw std::runtime_error("unsupported time unit");
      if (metric.empty())
        out[name].raw.push_back(n);
      else if (metric == "median")
        out[name].median = n;
      else if (metric == "stddev")
        out[name].stddev = n;
    } while (consume(','));
    require(']');
    return out;
  }

 private:
  void trim() {
    const auto pos = data_.find_first_not_of(" \t\r\n");
    if (pos == data_.npos) throw std::runtime_error("truncated JSON");
    data_.remove_prefix(pos);
  }
  bool consume(char c) {
    trim();
    if (data_.front() != c) return false;
    data_.remove_prefix(1);
    return true;
  }
  void require(char c) {
    if (!consume(c)) throw std::runtime_error(std::string("expected ") + c);
  }
  std::string quoted() {
    require('"');
    std::string s;
    while (!data_.empty()) {
      char c = data_.front();
      data_.remove_prefix(1);
      if (c == '"') return s;
      if (c == '\\' && !data_.empty()) {
        c = data_.front();
        data_.remove_prefix(1);
      }
      s.push_back(c);
    }
    throw std::runtime_error("unterminated string");
  }
  std::string_view data_;
};

auto read(const char* file) {
  std::ifstream in(file);
  if (!in) throw std::runtime_error(std::string("cannot open ") + file);
  const std::string data{std::istreambuf_iterator<char>(in), {}};
  return Report(data).parse();
}

void cell(std::optional<double> value) {
  std::cout << std::setw(12);
  if (value)
    std::cout << *value;
  else
    std::cout << "-";
}
}  // namespace

int main(int argc, char** argv) try {
  const bool check = argc == 4 && std::string_view(argv[3]) == "--check";
  if (argc != 3 && !check) {
    std::cerr << "usage: ome_bench_compare BEFORE.json AFTER.json [--check]\n";
    return 2;
  }
  const auto before = read(argv[1]), after = read(argv[2]);
  std::cout << std::fixed << std::setprecision(2) << std::left << std::setw(36)
            << "Median CPU time" << std::right
            << "   before ns    after ns    change %  SD old(ns)  SD new(ns)    CV old %    "
               "CV new %\n";
  unsigned compared = 0;
  bool regression = false;
  for (auto& [name, old] : before) {
    if (!after.contains(name)) {
      std::cerr << "missing from after: " << name << '\n';
      continue;
    }
    const auto& current = after.at(name);
    auto a = old.value(), b = current.value();
    if (a <= 0) throw std::runtime_error("invalid baseline for " + name);
    std::cout << std::left << std::setw(36) << name << std::right;
    cell(a);
    cell(b);
    cell(100 * (b / a - 1));
    cell(old.stddev);
    cell(current.stddev);
    cell(old.cv);
    cell(current.cv);
    if (b > a * 1.05) regression = true;
    std::cout << (b > a * 1.05 ? "  >5% slower" : "") << '\n';
    ++compared;
  }
  if (!compared) throw std::runtime_error("no common benchmarks");
  return check && (regression || compared != before.size()) ? 1 : 0;
} catch (const std::exception& e) {
  std::cerr << e.what() << '\n';
  return 1;
}
