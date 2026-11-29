// fixture.cc —— 记录解析：一行一个事实，`key value...`，`#` 起注释。
//
// 为什么手写而不复用 JSON：判据要的是「缺字段当场报错、错字段当场报错」，而 `frontend/json.hh`
// 只有写侧。多写一个读侧就多一处会与记录格式漂的地方，不如把格式收在这里。
#include "tick_plan/plan.hh"

#include <charconv>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace simplexc {
namespace tick {
namespace {

std::vector<std::string> split_ws(const std::string& line) {
  std::vector<std::string> out;
  std::istringstream in(line);
  std::string tok;
  while (in >> tok) out.push_back(tok);
  return out;
}

long long parse_i64(const std::string& text, const std::string& what, int line_no) {
  long long v = 0;
  const char* first = text.data();
  const char* last = first + text.size();
  const auto r = std::from_chars(first, last, v);
  if (r.ec != std::errc() || r.ptr != last) {
    throw std::runtime_error("夹具第 " + std::to_string(line_no) + " 行：" + what + " 不是整数：" +
                             text);
  }
  return v;
}

}  // namespace

Fixture load_fixture(const std::string& path) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("读不了夹具 " + path);

  Fixture fx;
  std::string raw;
  int line_no = 0;
  while (std::getline(in, raw)) {
    ++line_no;
    const std::size_t hash = raw.find('#');
    const std::string line = (hash == std::string::npos ? raw : raw.substr(0, hash));
    const std::vector<std::string> t = split_ws(line);
    if (t.empty()) continue;
    const std::string& key = t[0];
    auto need = [&](std::size_t n) {
      if (t.size() < n) {
        throw std::runtime_error("夹具第 " + std::to_string(line_no) + " 行：" + key + " 缺字段");
      }
    };
    if (key == "fixture") {
      need(2);
      fx.name = t[1];
    } else if (key == "scaffold") {
      need(2);
      fx.scaffold = t[1];
    } else if (key == "fragment") {
      need(2);
      fx.fragment = t[1];
    } else if (key == "ticks") {
      need(2);
      fx.ticks = static_cast<int>(parse_i64(t[1], "ticks", line_no));
    } else if (key == "halt_tick") {
      need(2);
      fx.halt_tick = static_cast<int>(parse_i64(t[1], "halt_tick", line_no));
    } else if (key == "output_slots") {
      need(3);
      fx.output_slots = {parse_i64(t[1], "y 槽位", line_no), parse_i64(t[2], "z 槽位", line_no)};
    } else if (key == "run_counter") {
      need(2);
      fx.run_counter = parse_i64(t[1], "run_counter 槽位", line_no);
    } else if (key == "seed") {
      need(3);
      fx.seeds.emplace_back(parse_i64(t[1], "seed 槽位", line_no),
                            parse_i64(t[2], "seed 值", line_no));
    } else if (key == "input") {
      need(3);
      fx.inputs.emplace_back(parse_i64(t[1], "p", line_no), parse_i64(t[2], "q", line_no));
    } else if (key == "source") {
      /* source <id> <ty> <kind> <value|slot> [version] */
      need(5);
      Source s;
      s.id = t[1];
      s.ty = t[2];
      s.kind = t[3];
      s.arg = parse_i64(t[4], "source 值/槽位", line_no);
      if (s.kind == "state") {
        if (t.size() >= 6 && t[5] != "-") s.version = t[5];
      } else if (s.kind != "const") {
        throw std::runtime_error("夹具第 " + std::to_string(line_no) +
                                 " 行：source 种类只能是 const|state");
      }
      fx.sources.push_back(std::move(s));
    } else if (key == "compute") {
      need(6);
      fx.computes.push_back({t[1], t[2], t[3], t[4], t[5]});
    } else if (key == "select") {
      need(6);
      fx.selects.push_back({t[1], t[2], t[3], t[4], t[5]});
    } else if (key == "reader") {
      need(3);
      Reader r;
      r.role = t[1];
      r.value = t[2];
      if (t.size() >= 4 && t[3] != "-") r.cond = t[3];
      fx.readers.push_back(std::move(r));
    } else if (key == "effect") {
      need(2);
      Effect e;
      e.kind = t[1];
      if (e.kind == "halt") {
        e.slot = 0; /* `halt` 只设置停机条件，没有落点 */
      } else {
        need(4);
        e.slot = parse_i64(t[2], "effect 槽位", line_no);
        e.value = t[3];
      }
      fx.effects.push_back(std::move(e));
    } else if (key == "guard") {
      need(3);
      fx.guards.push_back({t[1], t[2]});
    } else if (key == "step") {
      need(3);
      Step st;
      st.kind = t[1];
      st.slot_or_id = t[2];
      if (t.size() >= 4 && t[3] != "-") st.version = t[3];
      fx.steps.push_back(std::move(st));
    } else {
      throw std::runtime_error("夹具第 " + std::to_string(line_no) + " 行：不认识的关键字 " + key);
    }
  }
  if (fx.name.empty()) throw std::runtime_error("夹具 " + path + " 没有 fixture 名");
  if (fx.readers.empty()) throw std::runtime_error("夹具 " + path + " 没有 reader");
  if (fx.computes.empty()) throw std::runtime_error("夹具 " + path + " 没有 compute");
  return fx;
}

}  // namespace tick
}  // namespace simplexc
