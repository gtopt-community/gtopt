// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_status_progress.cpp
 * @brief     Generic "progress" block of solver_status.json
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Invariants: a document without `progress` is byte-identical to the
 * former schema (no key, same bytes as the document with the block cut
 * out); the block is written right after `"status"`, only its set members
 * and in contract order; it parses back; the SDDP builder never sets it;
 * `write_solver_status_document` writes the serialised bytes atomically.
 */

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/sddp_types.hpp>
#include <gtopt/solver_status.hpp>
#include <gtopt/solver_status_document.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{
namespace fs = std::filesystem;

/// A document with the members every writer sets.
[[nodiscard]] SolverStatusDocument sp_base_doc()
{
  return SolverStatusDocument {
      .gtopt_version = "1.2.3",
      .gtopt_revision = "abc",
      .timestamp = 1700000000.125,
      .elapsed_s = 12.5,
      .pid = 4242,
      .status = "running",
      .iteration = 3,
      .lower_bound = 10.0,
      .upper_bound = 11.0,
      .gap = 0.1,
      .converged = false,
  };
}

/// @p json with the `"progress": {...},\n` member removed (the block is a
/// flat object, so the first `}` after the key closes it).
[[nodiscard]] std::string sp_cut_progress(const std::string& json)
{
  const auto key = json.find("\"progress\"");
  if (key == std::string::npos) {
    return json;
  }
  const auto line = json.rfind('\n', key);
  const auto close = json.find('}', key);
  REQUIRE(close != std::string::npos);
  // `},\n` -> drop through the comma and keep the next line's newline.
  auto end = close + 1;
  if (end < json.size() && json[end] == ',') {
    ++end;
  }
  return json.substr(0, line) + json.substr(end);
}

[[nodiscard]] std::string sp_read(const fs::path& file)
{
  std::ifstream in(file, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

}  // namespace

TEST_CASE("status progress: absent block leaves the document unchanged")
{
  const auto doc = sp_base_doc();
  const auto json = solver_status_to_json(doc);
  REQUIRE_FALSE(json.empty());
  CHECK_FALSE(json.contains("progress"));

  // The exact bytes of the former schema for this document.
  CHECK(json
        == "{\n"
           "  \"version\": 1,\n"
           "  \"gtopt_version\": \"1.2.3\",\n"
           "  \"gtopt_revision\": \"abc\",\n"
           "  \"timestamp\": 1.700000000125e9,\n"
           "  \"elapsed_s\": 12.5,\n"
           "  \"pid\": 4242,\n"
           "  \"status\": \"running\",\n"
           "  \"iteration\": 3,\n"
           "  \"lower_bound\": 10,\n"
           "  \"upper_bound\": 11,\n"
           "  \"gap\": 0.1,\n"
           "  \"converged\": false\n"
           "}\n");

  // An empty progress optional is the same document.
  auto with_empty = doc;
  with_empty.progress.reset();
  CHECK(solver_status_to_json(with_empty) == json);
}

TEST_CASE("status progress: the block is inserted after status, only")
{
  const auto base = solver_status_to_json(sp_base_doc());
  auto doc = sp_base_doc();

  SUBCASE("kind only")
  {
    doc.progress = StatusProgress {.kind = "dae"};
    const auto json = solver_status_to_json(doc);
    CHECK(
        json.contains("  \"status\": \"running\",\n"
                      "  \"progress\": {\n"
                      "    \"kind\": \"dae\"\n"
                      "  },\n"
                      "  \"iteration\": 3,\n"));
    CHECK(sp_cut_progress(json) == base);
  }
  SUBCASE("every member")
  {
    doc.progress = StatusProgress {
        .kind = "dae",
        .label = "fault bus 7",
        .unit = "s",
        .t_start = 0.0,
        .t = 1.25,
        .t_end = 10.0,
        .done = 2,
        .total = 8,
        .steps = 1500,
        .rejected = 12,
        .iterations = 4200,
        .factorizations = 37,
        .events = 3,
        .step_size = 0.001,
        .eta_s = 42.5,
    };
    const auto json = solver_status_to_json(doc);
    CHECK(sp_cut_progress(json) == base);

    // member order = contract order
    std::size_t pos = json.find("\"progress\"");
    for (const auto* key : {"kind",
                            "label",
                            "unit",
                            "t_start",
                            "\"t\"",
                            "t_end",
                            "done",
                            "total",
                            "steps",
                            "rejected",
                            "iterations",
                            "factorizations",
                            "events",
                            "step_size",
                            "eta_s"})
    {
      const auto next = json.find(key, pos);
      CHECK_MESSAGE(next != std::string::npos, key);
      CHECK_MESSAGE(next > pos, key);
      pos = next;
    }

    using daw::json::from_json;
    CHECK(from_json<std::string>(json, "progress.kind") == "dae");
    CHECK(from_json<std::string>(json, "progress.label") == "fault bus 7");
    CHECK(from_json<std::string>(json, "progress.unit") == "s");
    CHECK(from_json<double>(json, "progress.t") == doctest::Approx(1.25));
    CHECK(from_json<double>(json, "progress.t_end") == doctest::Approx(10.0));
    CHECK(from_json<double>(json, "progress.t_start") == doctest::Approx(0.0));
    CHECK(from_json<std::int64_t>(json, "progress.done") == 2);
    CHECK(from_json<std::int64_t>(json, "progress.total") == 8);
    CHECK(from_json<std::int64_t>(json, "progress.steps") == 1500);
    CHECK(from_json<std::int64_t>(json, "progress.rejected") == 12);
    CHECK(from_json<std::int64_t>(json, "progress.iterations") == 4200);
    CHECK(from_json<std::int64_t>(json, "progress.factorizations") == 37);
    CHECK(from_json<std::int64_t>(json, "progress.events") == 3);
    CHECK(from_json<double>(json, "progress.step_size")
          == doctest::Approx(0.001));
    CHECK(from_json<double>(json, "progress.eta_s") == doctest::Approx(42.5));
    // the rest of the document is untouched
    CHECK(from_json<std::int64_t>(json, "iteration") == 3);
  }
  SUBCASE("non-finite values are left out (status_number)")
  {
    doc.progress = StatusProgress {
        .kind = "sweep",
        .t = status_number(std::numeric_limits<double>::quiet_NaN(), 6),
        .done = 1,
        .total = 4,
        .eta_s = status_number(std::numeric_limits<double>::infinity(), 1),
    };
    const auto json = solver_status_to_json(doc);
    CHECK_FALSE(json.contains("\"t\""));
    CHECK_FALSE(json.contains("eta_s"));
    CHECK(json.contains("\"done\": 1"));
    CHECK(sp_cut_progress(json) == base);
  }
}

TEST_CASE("status progress: a progress-only document (no SDDP members)")
{
  // What a non-planning program (a DAE integration) publishes: header,
  // status and the progress block, nothing SDDP-shaped.
  const SolverStatusDocument doc {
      .elapsed_s = 3.0,
      .status = "running",
      .progress =
          StatusProgress {
              .kind = "dae",
              .unit = "s",
              .t = 0.5,
              .t_end = 2.0,
          },
  };
  const auto json = solver_status_to_json(doc);
  CHECK_FALSE(json.contains("iteration"));
  CHECK_FALSE(json.contains("history"));
  CHECK_FALSE(json.contains("max_iterations"));
  CHECK(daw::json::from_json<double>(json, "progress.t_end")
        == doctest::Approx(2.0));
}

TEST_CASE("status progress: the SDDP builder never sets it")
{
  const SolverStatusSnapshot snap {
      .iteration_index = IterationIndex {2},
      .gap = 0.5,
      .lower_bound = 1.0,
      .upper_bound = 2.0,
      .max_iterations = 10,
  };
  const auto doc = build_iteration_status({}, 1.0, snap);
  CHECK_FALSE(doc.progress.has_value());
  CHECK_FALSE(solver_status_to_json(doc).contains("progress"));
}

TEST_CASE("write_solver_status_document: atomic write of the JSON")
{
  const auto dir = gtopt::test::unique_test_dir("sp_write");
  const auto path = dir / "solver_status.json";
  auto doc = sp_base_doc();
  doc.progress = StatusProgress {
      .kind = "dae",
      .done = 1,
      .total = 3,
  };

  REQUIRE(write_solver_status_document(doc, path.string()).has_value());
  CHECK(sp_read(path) == solver_status_to_json(doc));

  // a rewrite replaces the whole file (durable = false: no fsync)
  doc.progress->done = 2;
  REQUIRE(write_solver_status_document(doc, path.string(), false).has_value());
  CHECK(sp_read(path) == solver_status_to_json(doc));
  CHECK(sp_read(path).contains("\"done\": 2"));

  // no temporary is left next to it
  for (const auto& e : fs::directory_iterator(dir)) {
    CHECK(e.path().filename() == "solver_status.json");
  }

  // errors are values, never exceptions
  CHECK_FALSE(write_solver_status_document(doc, "").has_value());
  fs::create_directories(dir / "adir");
  CHECK_FALSE(
      write_solver_status_document(doc, (dir / "adir").string()).has_value());

  // a document daw refuses (NaN in a non-optional double) is an error
  auto bad = doc;
  bad.elapsed_s = std::numeric_limits<double>::quiet_NaN();
  const auto failed =
      write_solver_status_document(bad, (dir / "bad.json").string());
  CHECK_FALSE(failed.has_value());
  CHECK_FALSE(fs::exists(dir / "bad.json"));
  fs::remove_all(dir);
}
