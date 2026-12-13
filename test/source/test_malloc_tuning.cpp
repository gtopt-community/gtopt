// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <optional>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/main_options.hpp>
#include <gtopt/malloc_tuning.hpp>
#include <gtopt/platform/process.hpp>

using namespace gtopt;

namespace
{

using Args = std::vector<std::string>;

}  // namespace

TEST_CASE("malloc switch values match the option parser")  // NOLINT
{
  for (const auto* v : {"1", "true", "yes", "on"}) {
    CAPTURE(v);
    CHECK(parse_malloc_switch(v).value_or(false));
  }
  for (const auto* v : {"0", "false", "no", "off"}) {
    CAPTURE(v);
    CHECK_FALSE(parse_malloc_switch(v).value_or(true));
  }
  for (const auto* v : {"", "always", "2", "enable", " on", "ON", "True"}) {
    CAPTURE(v);
    CHECK_FALSE(parse_malloc_switch(v).has_value());
  }
}

TEST_CASE("malloc_thp_requested is off by default")  // NOLINT
{
  CHECK_FALSE(malloc_thp_requested(Args {}, nullptr));
  CHECK_FALSE(malloc_thp_requested(
      Args {
          "case.json",
          "--solver",
          "cplex",
      },
      nullptr));
  // Flags that merely start with the same letters are not the switch.
  CHECK_FALSE(malloc_thp_requested(
      Args {
          "--malloc-thpx",
          "--malloc",
          "--malloc-thp-x=on",
      },
      nullptr));
}

TEST_CASE("malloc_thp_requested reads the flag forms")  // NOLINT
{
  CHECK(malloc_thp_requested(
      Args {
          "case.json",
          "--malloc-thp",
      },
      nullptr));
  CHECK(malloc_thp_requested(
      Args {
          "--malloc-thp",
          "--solver",
          "cplex",
          "case.json",
      },
      nullptr));
  CHECK(malloc_thp_requested(
      Args {
          "--malloc-thp=on",
      },
      nullptr));
  CHECK(malloc_thp_requested(
      Args {
          "--malloc-thp=1",
      },
      nullptr));
  CHECK_FALSE(malloc_thp_requested(
      Args {
          "--malloc-thp=off",
      },
      nullptr));
  // A value the option parser rejects never switches it on.
  CHECK_FALSE(malloc_thp_requested(
      Args {
          "--malloc-thp=always",
      },
      nullptr));
  // Like the option parser, the flag takes a following token that does
  // not start with '-' as its value ...
  CHECK_FALSE(malloc_thp_requested(
      Args {
          "--malloc-thp",
          "off",
      },
      nullptr));
  CHECK(malloc_thp_requested(
      Args {
          "--malloc-thp",
          "on",
          "case.json",
      },
      nullptr));
  // ... so a planning file right after the bare flag is a bad value: not
  // requested here, and the option parser rejects the command line.
  CHECK_FALSE(malloc_thp_requested(
      Args {
          "--malloc-thp",
          "case.json",
      },
      nullptr));
}

TEST_CASE("malloc_thp_requested: last flag wins, flag beats env")  // NOLINT
{
  CHECK_FALSE(malloc_thp_requested(
      Args {
          "--malloc-thp",
          "--malloc-thp=off",
      },
      nullptr));
  CHECK(malloc_thp_requested(
      Args {
          "--malloc-thp=off",
          "--malloc-thp",
      },
      nullptr));
  CHECK(malloc_thp_requested(Args {}, "1"));
  CHECK(malloc_thp_requested(Args {}, "on"));
  CHECK_FALSE(malloc_thp_requested(Args {}, "0"));
  CHECK_FALSE(malloc_thp_requested(Args {}, ""));
  CHECK_FALSE(malloc_thp_requested(Args {}, "garbage"));
  CHECK_FALSE(malloc_thp_requested(
      Args {
          "--malloc-thp=off",
      },
      "1"));
  CHECK(malloc_thp_requested(
      Args {
          "--malloc-thp",
      },
      "0"));
}

TEST_CASE("malloc_conf_with_thp keeps the user's MALLOC_CONF")  // NOLINT
{
  CHECK(malloc_conf_with_thp("") == "thp:always,metadata_thp:always");
  CHECK(malloc_conf_with_thp("narenas:4")
        == "thp:always,metadata_thp:always,narenas:4");
  // jemalloc applies one string left to right: the user's own thp entry
  // comes later, so it wins over the switch.
  const auto conf = malloc_conf_with_thp("thp:never,dirty_decay_ms:5000");
  CHECK(conf == "thp:always,metadata_thp:always,thp:never,dirty_decay_ms:5000");
  CHECK(conf.rfind("thp:never") > conf.find("thp:always"));
  // The switch never drops background_thread: that lives in the binary's
  // `malloc_conf` symbol, which `$MALLOC_CONF` only adds to.
  CHECK(conf.find("background_thread") == std::string::npos);
}

TEST_CASE("malloc_conf_with_thp exact strings")  // NOLINT
{
  // Byte-exact jemalloc MALLOC_CONF for every input shape: no leading,
  // trailing or doubled separator.
  CHECK(malloc_conf_with_thp("") == malloc_thp_conf);
  CHECK(malloc_conf_with_thp(std::string_view {}) == malloc_thp_conf);
  CHECK(malloc_conf_with_thp("x:1") == "thp:always,metadata_thp:always,x:1");
  CHECK(malloc_conf_with_thp("thp:always,metadata_thp:always")
        == "thp:always,metadata_thp:always,thp:always,metadata_thp:always");
  // The user's string is kept verbatim, even its own stray separators.
  CHECK(malloc_conf_with_thp(",") == "thp:always,metadata_thp:always,,");
  CHECK(malloc_conf_with_thp(" narenas:4 ")
        == "thp:always,metadata_thp:always, narenas:4 ");
}

TEST_CASE("plan_malloc_thp: none, reexec once, then applied")  // NOLINT
{
  const Args on {
      "case.json",
      "--malloc-thp",
  };

  SUBCASE("not requested: nothing to do, whatever the environment")
  {
    const auto plan =
        plan_malloc_thp(Args {"case.json"}, nullptr, "1", "narenas:2");
    CHECK(plan.action == MallocThpAction::none);
    CHECK(plan.malloc_conf.empty());
  }

  SUBCASE("requested: exec with the merged MALLOC_CONF")
  {
    const auto plan = plan_malloc_thp(on, nullptr, nullptr, nullptr);
    CHECK(plan.action == MallocThpAction::reexec);
    CHECK(plan.malloc_conf == malloc_thp_conf);

    const auto with_user = plan_malloc_thp(on, nullptr, nullptr, "narenas:2");
    CHECK(with_user.action == MallocThpAction::reexec);
    CHECK(with_user.malloc_conf == "thp:always,metadata_thp:always,narenas:2");
  }

  SUBCASE("the marker stops a second exec")
  {
    const auto plan =
        plan_malloc_thp(on, nullptr, "1", "thp:always,metadata_thp:always");
    CHECK(plan.action == MallocThpAction::applied);
    CHECK(plan.malloc_conf.empty());
  }

  SUBCASE("replaying the plan converges after one exec")
  {
    // What main does: apply the plan to the environment, exec, plan again.
    const auto first = plan_malloc_thp(Args {}, "1", nullptr, "narenas:2");
    REQUIRE(first.action == MallocThpAction::reexec);
    const auto second =
        plan_malloc_thp(Args {}, "1", "1", first.malloc_conf.c_str());
    CHECK(second.action == MallocThpAction::applied);
  }

  SUBCASE("only the exact marker value counts")
  {
    CHECK(plan_malloc_thp(on, nullptr, "", nullptr).action
          == MallocThpAction::reexec);
    CHECK(plan_malloc_thp(on, nullptr, "0", nullptr).action
          == MallocThpAction::reexec);
  }

  SUBCASE("flag off overrides the env switch")
  {
    CHECK(
        plan_malloc_thp(Args {"--malloc-thp=off"}, "1", nullptr, nullptr).action
        == MallocThpAction::none);
  }
}

TEST_CASE("active_thp_mode parses the sysfs text")  // NOLINT
{
  CHECK(active_thp_mode("always [madvise] never\n").value_or("") == "madvise");
  CHECK(active_thp_mode("[always] madvise never").value_or("") == "always");
  CHECK(active_thp_mode("always madvise [never]").value_or("") == "never");
  CHECK_FALSE(active_thp_mode("always madvise never").has_value());
  CHECK_FALSE(active_thp_mode("").has_value());
  CHECK_FALSE(active_thp_mode("always [] never").has_value());
  CHECK_FALSE(active_thp_mode("always [madvise").has_value());
}

TEST_CASE("--malloc-thp agrees with the option parser")  // NOLINT
{
  // The launcher handles the switch before the option parser runs; both
  // must read the same command line the same way.
  const auto desc = make_options_description();
  const auto parsed = [&desc](const Args& args) -> std::optional<bool>
  {
    po::positional_options_description pos;
    pos.add("system-file", -1);
    po::variables_map vm;
    auto parser = po::command_line_parser(args).options(desc).positional(pos);
    po::store(parser, vm);
    return get_opt<bool>(vm, "malloc-thp");
  };

  for (const Args& args :
       {
           Args {"case.json"},
           Args {"case.json", "--malloc-thp"},
           Args {"--malloc-thp", "--solver", "cplex", "case.json"},
           Args {"--malloc-thp=on", "case.json"},
           Args {"--malloc-thp=off", "case.json"},
           Args {"--malloc-thp", "off", "case.json"},
           Args {"--malloc-thp", "yes", "case.json"},
           Args {"--malloc-thp=0", "--malloc-thp=1"},
       })
  {
    CAPTURE(args);
    CHECK(malloc_thp_requested(args, nullptr) == parsed(args).value_or(false));
  }

  // Bad values: the parser throws, the launcher does not switch it on.
  for (const Args& args :
       {
           Args {"--malloc-thp", "case.json"},
           Args {"--malloc-thp=always"},
       })
  {
    CAPTURE(args);
    CHECK_THROWS(parsed(args));
    CHECK_FALSE(malloc_thp_requested(args, nullptr));
  }
}

TEST_CASE("reexec_self refuses an empty argument vector")  // NOLINT
{
  CHECK_FALSE(platform::reexec_self({}));
}
