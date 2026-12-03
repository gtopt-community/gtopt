// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
// daw_json_link audit reproducer (internal audit).  Build:
//   clang++-22 -std=c++26 -O1 -g -fsanitize=address,undefined \
//     -fsanitize-recover=address,undefined -I<daw>/include \
//     -I<header_libraries>/include -I<utf_range>/include \
//     -DDAW_USE_EXCEPTIONS=true -DDAW_JSON_NO_SSE42 mini.cpp -o mini
//   python3 gen.py && ls cases/*.json | xargs ./mini
// Standalone daw_json_link harness: gtopt-like contracts under the policies
// gtopt uses (master vs fix/daw-overread).  Reads one JSON doc per file arg.
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <daw/json/daw_json_link.h>

using FileSched = std::string;
using Sched = std::variant<double, std::vector<double>, FileSched>;
using IdV = std::variant<int, std::string>;

struct Obj
{
  int uid;  // json_number<int>
  std::string name;  // json_string
  std::optional<std::string> on;  // json_string_null
  double x;  // json_number<double>
  std::optional<double> ox;  // json_number_null
  bool b;  // json_bool
  std::optional<bool> ob;  // json_bool_null
  std::optional<IdV> id;  // json_variant_null (SingleId)
  std::optional<Sched> sched;  // json_variant_null (FieldSched)
  std::string raw;  // json_string_raw
  std::optional<int> oi;  // json_number_null<int>
};

namespace daw::json
{
using jvtl_Id = json_variant_type_list<int, std::string>;
using jvtl_S = json_variant_type_list<double,
                                      json_link_no_name<std::vector<double>>,
                                      FileSched>;
template<>
struct json_data_contract<Obj>
{
  using type =
      json_member_list<json_number<"uid", int>,
                       json_string<"name", std::string>,
                       json_string_null<"on", std::optional<std::string>>,
                       json_number<"x", double>,
                       json_number_null<"ox", std::optional<double>>,
                       json_bool<"b", bool>,
                       json_bool_null<"ob", std::optional<bool>>,
                       json_variant_null<"id", std::optional<IdV>, jvtl_Id>,
                       json_variant_null<"sched", std::optional<Sched>, jvtl_S>,
                       json_string_raw<"raw", std::string>,
                       json_number_null<"oi", std::optional<int>>>;
};
}  // namespace daw::json

namespace o = daw::json::options;
constexpr auto Master = o::parse_flags<o::PolicyCommentTypes::hash,
                                       o::CheckedParseMode::yes,
                                       o::ExcludeSpecialEscapes::yes,
                                       o::IEEE754Precise::yes,
                                       o::UseExactMappingsByDefault::yes>;
constexpr auto Branch = o::parse_flags<o::PolicyCommentTypes::hash,
                                       o::CheckedParseMode::yes,
                                       o::ExcludeSpecialEscapes::yes,
                                       o::IEEE754Precise::yes,
                                       o::UseExactMappingsByDefault::yes,
                                       o::ExecModeTypes::runtime>;
constexpr auto Bounded =
    o::parse_flags<o::CheckedParseMode::yes, o::ExecModeTypes::runtime>;

static std::string esc(std::string const& s)
{
  std::string r;
  for (unsigned char c : s) {
    if (c < 32 || c > 126) {
      char b[8];
      std::snprintf(b, 8, "\\x%02x", c);
      r += b;
    } else
      r += char(c);
  }
  return r;
}
static std::string dump(Obj const& v)
{
  std::ostringstream os;
  os.precision(17);
  os << "uid=" << v.uid << " name=[" << esc(v.name)
     << "] on=" << (v.on ? "[" + esc(*v.on) + "]" : "-") << " x=" << v.x
     << " ox=" << (v.ox ? std::to_string(*v.ox) : "-") << " b=" << v.b
     << " ob=" << (v.ob ? (*v.ob ? "1" : "0") : "-") << " id=";
  if (!v.id)
    os << "-";
  else if (v.id->index() == 0)
    os << "int:" << std::get<0>(*v.id);
  else
    os << "str:[" << esc(std::get<1>(*v.id)) << "]";
  os << " sched=";
  if (!v.sched)
    os << "-";
  else if (v.sched->index() == 0)
    os << "real:" << std::get<0>(*v.sched);
  else if (v.sched->index() == 1)
    os << "vec:" << std::get<1>(*v.sched).size();
  else
    os << "file:[" << esc(std::get<2>(*v.sched)) << "]";
  os << " raw=[" << esc(v.raw)
     << "] oi=" << (v.oi ? std::to_string(*v.oi) : "-");
  return os.str();
}

template<auto Policy, bool AsString>
static std::string run(std::string const& doc)
{
  try {
    if constexpr (AsString) {
      std::string s =
          doc;  // zero-terminated mode, exact heap alloc for > 15 chars
      return "OK " + dump(daw::json::from_json<Obj>(s, Policy));
    } else {
      auto buf = std::make_unique<char[]>(doc.size());  // no NUL, exact size
      std::memcpy(buf.get(), doc.data(), doc.size());
      return "OK "
          + dump(daw::json::from_json<Obj>(
              std::string_view(buf.get(), doc.size()), Policy));
    }
  } catch (daw::json::json_exception const& e) {
    return std::string("ERR ") + e.reason();
  }
}

int main(int argc, char** argv)
{
  const char* only = std::getenv("ONLY");
  for (int i = 1; i < argc; ++i) {
    std::ifstream f(argv[i], std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    auto doc = ss.str();
    std::printf("== %s: %s\n", argv[i], esc(doc).c_str());
    auto sel = [&](const char* n) { return !only || std::strstr(only, n); };
    if (sel("M"))
      std::printf("  master(str)  : %s\n", run<Master, true>(doc).c_str());
    if (sel("m"))
      std::printf("  master(view) : %s\n", run<Master, false>(doc).c_str());
    if (sel("B"))
      std::printf("  branch(view) : %s\n", run<Branch, false>(doc).c_str());
    if (sel("b"))
      std::printf("  branch(str)  : %s\n", run<Branch, true>(doc).c_str());
    if (sel("D"))
      std::printf("  default(str) : %s\n",
                  run<daw::json::options::parse_flags<>, true>(doc).c_str());
    if (sel("U"))
      std::printf("  bounded(view): %s\n", run<Bounded, false>(doc).c_str());
    std::fflush(stdout);
  }
}
