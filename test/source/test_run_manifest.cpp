// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_run_manifest.cpp
 * @brief     Run manifest: recording, hashing, JSON, audit block, e2e run
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <arrow/io/file.h>
#include <arrow/util/key_value_metadata.h>
#include <doctest/doctest.h>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/json_canonical.hpp>
#include <gtopt/main_options.hpp>
#include <gtopt/option_class.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/sha256.hpp>
#include <parquet/file_reader.h>
#include <parquet/metadata.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] std::string rm_read_text(const fs::path& p)
{
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void rm_write_text(const fs::path& p, std::string_view text)
{
  std::ofstream out(p, std::ios::binary);
  out << text;
}

[[nodiscard]] const ManifestEntry* rm_find_entry(
    const std::vector<ManifestEntry>& entries,
    std::string_view role,
    const fs::path& path)
{
  const auto abs = fs::absolute(path).lexically_normal().string();
  for (const auto& e : entries) {
    if (e.role == role && e.abs_path == abs) {
      return &e;
    }
  }
  return nullptr;
}

constexpr std::string_view k_rm_case_json = R"({
    "options": {"output_compression": "uncompressed"},
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
      "scenario_array": [{"uid": 1}]
    },
    "system": {
      "name": "manifest_case",
      "bus_array": [{"uid": 1, "name": "b1"}],
      "generator_array": [
        {"uid": 1, "name": "g1", "bus": 1, "gcost": 10.0, "capacity": 200.0}
      ],
      "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "capacity": 50.0}]
    }
  })";

}  // namespace

TEST_CASE("json_escape_string escapes JSON metacharacters")  // NOLINT
{
  CHECK(json_escape_string(R"(a"b\c)") == R"(a\"b\\c)");
  CHECK(json_escape_string("x\ny\tz") == R"(x\ny\tz)");
  CHECK(json_escape_string(std::string {"\x01", 1}) == R"(\u0001)");
  CHECK(json_escape_string("plain") == "plain");
}

TEST_CASE("RunManifest records cheaply and hashes once enabled")  // NOLINT
{
  auto& m = RunManifest::instance();
  const auto dir = gtopt::test::unique_test_dir("run_manifest_unit");
  const auto a = dir / "a.txt";
  const auto b = dir / "b.txt";
  rm_write_text(a, "alpha");
  rm_write_text(b, "beta");

  m.begin_run();
  REQUIRE_FALSE(m.enabled());
  const auto id = m.manifest_id();
  CHECK(id.size() == 32);

  SUBCASE("disabled: path and size only, no hash, no audit block")
  {
    m.record_input(manifest_role::input_table, a, "csv");
    const auto entries = m.entries();
    const auto* e = rm_find_entry(entries, manifest_role::input_table, a);
    REQUIRE(e != nullptr);
    CHECK(e->size == 5);
    CHECK(e->sha256.empty());
    CHECK(e->variant == "csv");
    CHECK_FALSE(m.audit_ref().has_value());
    CHECK(active_manifest_id().empty());
    CHECK(m.write(dir, "optimal").empty());
    CHECK_FALSE(fs::exists(dir / RunManifest::file_name));
  }

  SUBCASE("enable_inputs leaves the binary to record_binary")
  {
    // Another manifest than the process one: the binary entry of a
    // manifest survives begin_run().
    RunManifest own;
    const auto has_binary = [&own]
    {
      return std::ranges::any_of(
          own.entries(),
          [](const ManifestEntry& e)
          { return e.role == manifest_role::binary && !e.sha256.empty(); });
    };
    own.record_input(manifest_role::planning_json, a);
    CHECK(own.enable_inputs());
    CHECK(own.enabled());
    const auto entries = own.entries();
    const auto* ea = rm_find_entry(entries, manifest_role::planning_json, a);
    REQUIRE(ea != nullptr);
    CHECK(ea->sha256 == sha256_hex("alpha"));
    CHECK_FALSE(has_binary());
    own.record_binary();
    CHECK(has_binary());
    CHECK_FALSE(own.enable_inputs());  // already on
  }

  SUBCASE("enable hashes earlier entries; later entries hash on record")
  {
    m.record_input(manifest_role::planning_json, a);
    m.enable();
    CHECK(m.enabled());
    m.record_input(manifest_role::input_table, b, "parquet");
    // Duplicate record is a no-op.
    m.record_input(manifest_role::input_table, b, "parquet");

    const auto entries = m.entries();
    const auto* ea = rm_find_entry(entries, manifest_role::planning_json, a);
    const auto* eb = rm_find_entry(entries, manifest_role::input_table, b);
    REQUIRE(ea != nullptr);
    REQUIRE(eb != nullptr);
    CHECK(ea->sha256 == sha256_hex("alpha"));
    CHECK(eb->sha256 == sha256_hex("beta"));
    CHECK(
        std::ranges::count_if(entries,
                              [&](const ManifestEntry& e)
                              { return e.role == manifest_role::input_table; })
        == 1);
    // The binary is recorded as a process-scope entry.
    CHECK(std::ranges::any_of(entries,
                              [](const ManifestEntry& e)
                              {
                                return e.role == manifest_role::binary
                                    && e.process_scope && !e.sha256.empty();
                              }));
    CHECK(active_manifest_id() == id);

    const auto audit = m.audit_ref();
    REQUIRE(audit.has_value());
    CHECK(audit.value_or(RunAuditRef {}).manifest_id == id);
    CHECK(audit.value_or(RunAuditRef {}).manifest_file
          == RunManifest::file_name);

    const auto path = m.write(dir, "optimal");
    REQUIRE(fs::exists(path));
    const auto text = rm_read_text(path);
    CHECK(text.find(R"("format": "gtopt-run-manifest")") != std::string::npos);
    CHECK(text.find(R"("status": "optimal")") != std::string::npos);
    CHECK(text.find(sha256_hex("beta")) != std::string::npos);
    CHECK(text.find(R"("inputs_digest": ")") != std::string::npos);
  }

  SUBCASE("inputs_digest depends on content, not on record order")
  {
    m.enable();
    m.record_input(manifest_role::input_table, a);
    m.record_input(manifest_role::input_table, b);
    const auto d1 = m.inputs_digest();

    m.begin_run();
    m.enable();
    m.record_input(manifest_role::input_table, b);
    m.record_input(manifest_role::input_table, a);
    CHECK(m.inputs_digest() == d1);

    m.begin_run();
    rm_write_text(a, "ALPHA");
    m.enable();
    m.record_input(manifest_role::input_table, a);
    m.record_input(manifest_role::input_table, b);
    CHECK(m.inputs_digest() != d1);
  }

  SUBCASE("begin_run drops run inputs, keeps process inputs, new id")
  {
    m.record_input(manifest_role::input_table, a);
    m.record_process_input(manifest_role::solver_plugin, b);
    m.begin_run();
    CHECK(m.manifest_id() != id);
    const auto entries = m.entries();
    CHECK(rm_find_entry(entries, manifest_role::input_table, a) == nullptr);
    CHECK(rm_find_entry(entries, manifest_role::solver_plugin, b) != nullptr);
  }

  SUBCASE("unreadable file: recorded with an empty hash")
  {
    m.enable();
    m.record_input(manifest_role::input_table, dir / "missing.csv");
    const auto entries = m.entries();
    const auto* e =
        rm_find_entry(entries, manifest_role::input_table, dir / "missing.csv");
    REQUIRE(e != nullptr);
    CHECK(e->sha256.empty());
  }

  m.begin_run();
  fs::remove_all(dir);
}

TEST_CASE("gtopt_main writes the run manifest when enabled")  // NOLINT
{
  const auto base = gtopt::test::unique_test_dir("run_manifest_e2e");
  const auto json = base / "manifest_case.json";
  rm_write_text(json, k_rm_case_json);
  const auto out = base / "out";

  SUBCASE("off by default: no manifest, no audit, no metadata")
  {
    const auto rc = gtopt_main(MainOptions {
        .planning_files = {json.string()},
        .set_options = {"output_directory=" + out.string()},
    });
    REQUIRE(rc.has_value());
    CHECK(*rc == 0);
    CHECK_FALSE(fs::exists(out / RunManifest::file_name));
    const auto status = rm_read_text(out / "solver_status.json");
    CHECK(status.find("\"audit\"") == std::string::npos);
    CHECK(rm_read_text(out / "planning.json").find("provenance")
          == std::string::npos);
  }

  SUBCASE("on: inputs, model input hash, audit block, provenance, metadata")
  {
    const auto rc = gtopt_main(MainOptions {
        .planning_files = {json.string()},
        .set_options =
            {
                "output_directory=" + out.string(),
                "integrity_options.manifest=true",
            },
    });
    REQUIRE(rc.has_value());
    CHECK(*rc == 0);

    const auto manifest_path = out / RunManifest::file_name;
    REQUIRE(fs::exists(manifest_path));
    const auto text = rm_read_text(manifest_path);
    const auto& m = RunManifest::instance();
    const auto id = m.manifest_id();

    CHECK(text.find(R"("status": "optimal")") != std::string::npos);
    CHECK(text.find(id) != std::string::npos);
    // The planning JSON, hashed.
    CHECK(text.find(sha256_hex(rm_read_text(json))) != std::string::npos);
    // model_input_hash = SHA-256 of the pre-solve snapshot.
    const auto state_hash = sha256_hex(rm_read_text(out / "gtopt_state.json"));
    CHECK(m.model_input_hash() == state_hash);
    CHECK(text.find(R"("model_input_hash": ")" + state_hash)
          != std::string::npos);
    CHECK(text.find(R"("options": {)") != std::string::npos);
    CHECK(text.find(R"("name": ")") != std::string::npos);
    // the layout the result streams were written in.
    CHECK(text.contains(R"("output_partition_effective": "per_scene")"));
    CHECK_FALSE(text.contains(R"("output_failures")"));

    // Audit block in solver_status.json.
    const auto status = rm_read_text(out / "solver_status.json");
    CHECK(status.find("\"audit\"") != std::string::npos);
    CHECK(status.find(id) != std::string::npos);

    // Provenance member in the post-solve sidecar.
    const auto sidecar = rm_read_text(out / "planning.json");
    CHECK(sidecar.find(R"("provenance":{"manifest_id":")" + id)
          != std::string::npos);

    // gtopt.manifest_id in every Parquet output.
    int tagged = 0;
    for (const auto& entry : fs::recursive_directory_iterator(out)) {
      if (!entry.is_regular_file() || entry.path().extension() != ".parquet") {
        continue;
      }
      auto reader = parquet::ParquetFileReader::OpenFile(entry.path().string());
      const auto kv = reader->metadata()->key_value_metadata();
      REQUIRE(kv != nullptr);
      const auto value = kv->Get(RunManifest::metadata_key);
      REQUIRE(value.ok());
      CHECK(*value == id);
      ++tagged;
    }
    CHECK(tagged > 0);

    SUBCASE("reloading the sidecar records the parent manifest")
    {
      const auto out2 = base / "out2";
      const auto rc2 = gtopt_main(MainOptions {
          .planning_files = {(out / "planning.json").string()},
          .set_options =
              {
                  "output_directory=" + out2.string(),
                  "input_directory=" + base.string(),
                  "integrity_options.manifest=true",
              },
      });
      REQUIRE(rc2.has_value());
      CHECK(*rc2 == 0);
      const auto text2 = rm_read_text(out2 / RunManifest::file_name);
      CHECK(text2.find(R"("parent_manifest_id": ")" + id) != std::string::npos);
      // The reloaded provenance never reaches the model input.
      CHECK(rm_read_text(out2 / "gtopt_state.json").find("provenance")
            == std::string::npos);
    }
  }

  SUBCASE("deterministic: one solver thread, level-3 fingerprint, manifest")
  {
    const auto rc = gtopt_main(MainOptions {
        .planning_files = {json.string()},
        .deterministic = true,
        .set_options = {"output_directory=" + out.string()},
    });
    REQUIRE(rc.has_value());
    CHECK(*rc == 0);
    const auto state = rm_read_text(out / "gtopt_state.json");
    CHECK(state.find(R"("threads":1)") != std::string::npos);
    CHECK(state.find(R"("deterministic":true)") != std::string::npos);
    const auto text = rm_read_text(out / RunManifest::file_name);
    CHECK(text.find(R"("fingerprints": [)") != std::string::npos);
    CHECK(text.find(R"("flat": ")") != std::string::npos);
    bool level3 = false;
    for (const auto& entry : fs::directory_iterator(out)) {
      if (entry.path().filename().string().starts_with("lp_fingerprint_")) {
        level3 = rm_read_text(entry.path()).contains(R"("level": 3)");
      }
    }
    CHECK(level3);
  }

  SUBCASE("--manifest CLI shorthand")
  {
    const auto rc = gtopt_main(MainOptions {
        .planning_files = {json.string()},
        .run_manifest = true,
        .set_options = {"output_directory=" + out.string()},
    });
    REQUIRE(rc.has_value());
    CHECK(fs::exists(out / RunManifest::file_name));
  }

  RunManifest::instance().begin_run();
  fs::remove_all(base);
}

TEST_CASE("gtopt_main: a result file that cannot be written exits 7")  // NOLINT
{
  // Runner level (/ #830): a regular FILE sits where the
  // Generator stream directories go, so every Generator stream fails to
  // open.  The solve is optimal, the outputs are not: exit code 7,
  // manifest status "output_failed" with the failures listed, and no
  // file left under a Generator name.
  const auto base = gtopt::test::unique_test_dir("run_manifest_exit7");
  const auto json = base / "manifest_case.json";
  rm_write_text(json, k_rm_case_json);
  const auto out = base / "out";
  fs::create_directories(out);
  rm_write_text(out / "Generator", "not a directory");
  const auto rc = gtopt_main(MainOptions {
      .planning_files = {json.string()},
      .set_options =
          {
              "output_directory=" + out.string(),
              "integrity_options.manifest=true",
          },
  });
  REQUIRE(rc.has_value());
  CHECK(*rc == 7);  // exit_code::output_failure
  const auto text = rm_read_text(out / RunManifest::file_name);
  CHECK(text.contains(R"("status": "output_failed")"));
  CHECK(text.contains(R"("output_failures": [)"));
  CHECK(text.contains("Generator"));
  CHECK(fs::is_regular_file(out / "Generator"));
  fs::remove_all(base);
}

TEST_CASE(
    "RunManifest option classes cover every PlanningOptions key")  // NOLINT
{
  // Materialise the built-in defaults (applied as `--set` overlays) plus
  // the C++-defaulted fields that gtopt-defaults.conf does not carry, so
  // every override is serialised.
  const auto& defaults = builtin_defaults();
  Planning planning {};
  for (std::size_t i = 0; i < defaults.size(); ++i) {
    const auto& spec = defaults.specs()[i];
    std::string group = std::string {spec.section} + "_options";
    if (spec.section == "planning") {
      group.clear();
    }
    std::string leaf {spec.key};
    std::ranges::replace(leaf, '-', '_');
    std::string path = group;
    if (!path.empty()) {
      path += '.';
    }
    path += leaf;
    // A few DefaultRef-only defaults (e.g. sddp max-iterations-level0)
    // have no PlanningOptions JSON member; skip those.
    if (!apply_set_options_checked(
            planning, {path + "=" + std::string {defaults.text(i)}}))
    {
      continue;
    }
  }
  auto& po = planning.options;
  po.model_options.ac_check_threads = 1;
  po.model_options.ldf_ac_threads = 1;
  po.input_options.long_index_build = LongIndexBuild::sorted;
  po.cascade_options.write_level_outputs = true;
  auto& mx = po.lp_matrix_options;
  mx.compute_stats = true;
  mx.label_meta_without_names = true;
  mx.share_label_meta = true;
  mx.deferred_label_check = true;
  mx.lp_build_threads = 1;
  mx.drop_element_collections = true;
  mx.output_plan = OutputPlanMode::capture;
  mx.output_plan_max_cells = 16;
  mx.output_plan_storage = ResidentStorage::memory;
  mx.aperture_resident_storage = ResidentStorage::memory;
  mx.solution_cache_storage = ResidentStorage::memory;
  mx.basis_storage = ResidentStorage::memory;
  mx.aperture_resident_collections = true;
  mx.validation.enable = true;

  const auto text = planning_options_to_json(po);
  const auto root = jcs::parse(text);
  REQUIRE(root.has_value());
  REQUIRE(root->is_object());
  REQUIRE_FALSE(root->members.empty());

  for (const auto& [key, value] : root->members) {
    INFO("top-level option: ", key);
    REQUIRE(option_class_for_path(key).has_value());
    if (value.is_object()) {
      for (const auto& [leaf, unused] : value.members) {
        static_cast<void>(unused);
        std::string path = key;
        path += '.';
        path += leaf;
        INFO("nested option: ", path);
        REQUIRE(option_class_for_path(path).has_value());
      }
    }
  }

  for (const auto& o : option_class_overrides()) {
    INFO("override: ", o.group, ".", o.leaf);
    const auto* group = root->find(o.group);
    REQUIRE(group != nullptr);
    REQUIRE(group->is_object());
    if (group->find(o.leaf) == nullptr) {
      // DefaultRef-only keys (e.g. sddp pool_cpu_factor) live in
      // gtopt-defaults.conf without a PlanningOptions JSON member.
      const std::string section(o.group.substr(0, o.group.size() - 8));
      std::string key(o.leaf);
      std::ranges::replace(key, '_', '-');
      const bool in_defaults =
          std::ranges::any_of(defaults.specs(),
                              [&](const DefaultSpec& s)
                              { return s.section == section && s.key == key; });
      REQUIRE(in_defaults);
    }
    const auto group_cls = option_group_class(o.group);
    REQUIRE(group_cls.has_value());
    CHECK(group_cls.value_or(OptionClass::cosmetic) != o.cls);
  }
}

TEST_CASE("RunManifest run-configuration signatures separate option classes")
{
  auto& m = RunManifest::instance();
  const auto make_json = [](int threads, int decimals, double fail_cost)
  {
    PlanningOptions o;
    o.solver_options.threads = threads;
    o.output_round_decimals = decimals;
    o.model_options.demand_fail_cost = fail_cost;
    return planning_options_to_json(o);
  };

  m.begin_run();
  m.set_options_json(make_json(1, 7, 1000.0));
  const auto model0 = m.model_signature();
  const auto result0 = m.result_signature();
  const auto config0 = m.config_signature();
  REQUIRE(model0.size() == 64);
  REQUIRE(result0.size() == 64);
  REQUIRE(config0.size() == 64);

  SUBCASE("cosmetic option changes only config_signature")
  {
    m.set_options_json(make_json(1, 3, 1000.0));
    CHECK(m.model_signature() == model0);
    CHECK(m.result_signature() == result0);
    CHECK(m.config_signature() != config0);
  }

  SUBCASE("numerical option changes result and config signatures")
  {
    m.set_options_json(make_json(4, 7, 1000.0));
    CHECK(m.model_signature() == model0);
    CHECK(m.result_signature() != result0);
    CHECK(m.config_signature() != config0);
  }

  SUBCASE("model option changes all three signatures")
  {
    m.set_options_json(make_json(1, 7, 2000.0));
    CHECK(m.model_signature() != model0);
    CHECK(m.result_signature() != result0);
    CHECK(m.config_signature() != config0);
  }

  SUBCASE("to_json writes the three signatures")
  {
    const auto text = m.to_json("optimal");
    CHECK(text.contains(R"("model_signature": ")"));
    CHECK(text.contains(R"("result_signature": ")"));
    CHECK(text.contains(R"("config_signature": ")"));
  }

  m.begin_run();
  CHECK(m.model_signature().empty());
  CHECK(m.result_signature().empty());
  CHECK(m.config_signature().empty());
}
