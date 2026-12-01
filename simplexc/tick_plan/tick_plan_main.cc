// tick_plan_main.cc —— 离线入口：夹具 → 判定 → `.si`（不接游戏、不碰 native/）。
//
// 为什么入口单独一个 exe：判据要能「跑同一份夹具、只换一个开关」地复跑正反例，
// 而生产 CLI 的默认路径不该因为这个切片多出一条模式。
//
// 用法
// ----
//   tick_plan --fixture <txt> [--fixture <txt> …] --out-dir <dir> [--report <json>]
//             [--baseline] [--reference]
//             [--option narrow_first|eager_rhs|assuage_calls|reuse_written]
//
// 输出（每个夹具一份）：
//   <out-dir>/<name>.si        计划落成的完整 `.si`（拒绝时 = 外壳 + 原稿片段）
//   <out-dir>/<name>.plan.txt  判定摘要：计划种类、守卫、原因逐条
// 退出码：0 = 全部判定完成（拒绝也是完成）；1 = 读/写/装配失败；2 = 参数错误。
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "tick_plan/plan.hh"

namespace tick = simplexc::tick;

namespace {

struct Args {
  std::vector<std::string> fixtures;
  std::string out_dir;
  std::string report;
  bool baseline = false;
  bool reference = false;
  tick::Options opt;
};

const char* kPlanName[] = {"keep_original", "eager", "shared_guard", "unconditional"};

std::string read_text(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("读不了 " + path);
  std::ostringstream buf;
  buf << in.rdbuf();
  return buf.str();
}

bool write_text(const std::string& path, const std::string& text) {
  std::ofstream out(path, std::ios::binary);
  if (!out) return false;
  out << text;
  return out.good();
}

std::string json_escape(const std::string& s) {
  std::string out;
  for (const char c : s) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (c == '\n') {
      out += "\\n";
    } else {
      out += c;
    }
  }
  return out;
}

void usage() {
  std::fprintf(stderr,
               "用法：tick_plan --fixture <txt> [--fixture <txt> …] --out-dir <dir>\n"
               "                 [--report <json>] [--option narrow_first|eager_rhs|assuage_calls|"
               "reuse_written]\n"
               "退出码：0 = 判定完成（拒绝也算完成）/ 1 = 读写失败 / 2 = 参数错误\n");
}

}  // namespace

int main(int argc, char** argv) {
  Args args;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> const char* { return (i + 1 < argc) ? argv[++i] : nullptr; };
    if (a == "--fixture") {
      const char* p = next();
      if (p == nullptr) {
        usage();
        return 2;
      }
      args.fixtures.emplace_back(p);
    } else if (a == "--out-dir") {
      const char* p = next();
      if (p == nullptr) {
        usage();
        return 2;
      }
      args.out_dir = p;
    } else if (a == "--report") {
      const char* p = next();
      if (p == nullptr) {
        usage();
        return 2;
      }
      args.report = p;
    } else if (a == "--baseline") {
      args.baseline = true;
    } else if (a == "--reference") {
      args.reference = true;
    } else if (a == "--option") {
      const char* p = next();
      if (p == nullptr) {
        usage();
        return 2;
      }
      const std::string o = p;
      if (o == "narrow_first") {
        args.opt.narrow_first = true;
      } else if (o == "eager_rhs") {
        args.opt.eager_rhs = true;
      } else if (o == "assuage_calls") {
        args.opt.assuage_calls = true;
      } else if (o == "reuse_written") {
        args.opt.reuse_written = true;
      } else {
        std::fprintf(stderr, "不认识的 --option %s\n", o.c_str());
        return 2;
      }
    } else {
      usage();
      return 2;
    }
  }
  if (args.fixtures.empty() || (args.out_dir.empty() && !args.reference)) {
    usage();
    return 2;
  }

  /* `--reference`：打印**独立参考**（先算再选）对夹具里 `input` 行的逐拍输出。
     判据拿它当真值来源之一，所以它不经过 `analyze`。 */
  if (args.reference) {
    std::ostringstream out;
    try {
      for (const std::string& path : args.fixtures) {
        const tick::Fixture fx = tick::load_fixture(path);
        const auto got = tick::reference_outputs(fx, fx.inputs);
        for (std::size_t i = 0; i < got.size(); ++i) {
          out << "{\"name\": \"" << json_escape(fx.name) << "\", \"tick\": " << i
              << ", \"y\": " << got[i].first << ", \"z\": " << got[i].second << "}\n";
        }
      }
    } catch (const std::exception& e) {
      std::fprintf(stderr, "失败：%s\n", e.what());
      return 1;
    }
    std::fputs(out.str().c_str(), stdout);
    return 0;
  }

  std::error_code ec;
  std::filesystem::create_directories(args.out_dir, ec);
  if (ec) {
    std::fprintf(stderr, "建不了 %s：%s\n", args.out_dir.c_str(), ec.message().c_str());
    return 1;
  }

  std::ostringstream report;
  report << "{\n  \"fixtures\": [\n";
  bool first = true;
  try {
    for (const std::string& path : args.fixtures) {
      const tick::Fixture fx = tick::load_fixture(path);
      const tick::Plan plan = args.baseline ? tick::baseline_plan(fx) : tick::analyze(fx, args.opt);
      const std::string scaffold = read_text(fx.scaffold);
      const std::string program = tick::splice(scaffold, tick::emit_region(fx, plan));
      const std::string stem = args.out_dir + "/" + fx.name;
      if (!write_text(stem + ".si", program)) {
        std::fprintf(stderr, "写不了 %s.si\n", stem.c_str());
        return 1;
      }
      std::ostringstream plan_txt;
      plan_txt << "fixture: " << fx.name << "\n"
                << "plan: " << kPlanName[static_cast<int>(plan.kind)] << "\n"
                << "compute: " << plan.compute << "\n"
                << "guard: " << (plan.guard.empty() ? "-" : plan.guard) << "\n"
                << "unconditional:";
      for (const std::string& r : plan.unconditional) plan_txt << " " << r;
      plan_txt << "\nreasons:\n";
      for (const std::string& r : plan.reasons) plan_txt << "  - " << r << "\n";
      if (!write_text(stem + ".plan.txt", plan_txt.str())) {
        std::fprintf(stderr, "写不了 %s.plan.txt\n", stem.c_str());
        return 1;
      }

      if (!first) report << ",\n";
      first = false;
      report << "    {\"name\": \"" << json_escape(fx.name) << "\", \"plan\": \""
             << kPlanName[static_cast<int>(plan.kind)] << "\", \"guard\": \""
             << json_escape(plan.guard) << "\", \"reasons\": [";
      for (std::size_t i = 0; i < plan.reasons.size(); ++i) {
        if (i != 0) report << ", ";
        report << "\"" << json_escape(plan.reasons[i]) << "\"";
      }
      report << "]}";
      std::printf("%s: %s%s\n", fx.name.c_str(), kPlanName[static_cast<int>(plan.kind)],
                  plan.guard.empty() ? "" : (" guard=" + plan.guard).c_str());
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "失败：%s\n", e.what());
    return 1;
  }
  report << "\n  ]\n}\n";
  if (!args.report.empty() && !write_text(args.report, report.str())) {
    std::fprintf(stderr, "写不了报告 %s\n", args.report.c_str());
    return 1;
  }
  return 0;
}
