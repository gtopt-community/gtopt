/**
 * @file      lp_file_helpers.hpp
 * @brief     Test helpers for model files written through the file layer
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every model file is compressed by default (`lp_compression`, zstd).
 * Tests that read the LP / MPS text of `LinearInterface::write_lp` or
 * `SystemLP::write_lp` (codec left to the process-wide default) pin the
 * default to `none` for the test case with `PlainLpFiles`.
 */

#pragma once

#include <gtopt/file_io.hpp>

namespace gtopt::test
{

/// Scoped: model files are written uncompressed while it lives.
class PlainLpFiles
{
public:
  PlainLpFiles() noexcept
      : m_saved_ {fio::lp_file_codec()}
  {
    fio::set_lp_file_codec(fio::FileCodec::none);
  }
  PlainLpFiles(const PlainLpFiles&) = delete;
  PlainLpFiles& operator=(const PlainLpFiles&) = delete;
  PlainLpFiles(PlainLpFiles&&) = delete;
  PlainLpFiles& operator=(PlainLpFiles&&) = delete;
  ~PlainLpFiles() noexcept { fio::set_lp_file_codec(m_saved_); }

private:
  fio::FileCodec m_saved_;
};

}  // namespace gtopt::test
