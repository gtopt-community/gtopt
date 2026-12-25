// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
// Reader of the XOV1 instance files written by pdlp_dump.
#pragma once
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>
struct XovInstance
{
  int32_t n = 0, m = 0, nnz = 0, sense = 1;
  double offset = 0;
  std::vector<double> c, lb, ub, rl, ru, val, x, y, z;
  std::vector<int32_t> cs, ri;
  double pdlp_time = 0, pdlp_obj = 0, pdlp_status = 0;
};
inline XovInstance read_xov(const std::string& path)
{
  XovInstance I;
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f)
    throw std::runtime_error("cannot open " + path);
  char mg[4];
  int32_t h[4];
  auto rd = [&](void* p, size_t sz, size_t k)
  {
    if (std::fread(p, sz, k, f) != k)
      throw std::runtime_error("short read " + path);
  };
  rd(mg, 1, 4);
  rd(h, 4, 4);
  I.n = h[0];
  I.m = h[1];
  I.nnz = h[2];
  I.sense = h[3];
  rd(&I.offset, 8, 1);
  auto vd = [&](std::vector<double>& v, size_t k)
  {
    v.resize(k);
    rd(v.data(), 8, k);
  };
  auto vi = [&](std::vector<int32_t>& v, size_t k)
  {
    v.resize(k);
    rd(v.data(), 4, k);
  };
  vd(I.c, I.n);
  vd(I.lb, I.n);
  vd(I.ub, I.n);
  vd(I.rl, I.m);
  vd(I.ru, I.m);
  vi(I.cs, I.n + 1);
  vi(I.ri, I.nnz);
  vd(I.val, I.nnz);
  vd(I.x, I.n);
  vd(I.y, I.m);
  vd(I.z, I.n);
  double meta[3];
  rd(meta, 8, 3);
  I.pdlp_time = meta[0];
  I.pdlp_obj = meta[1];
  I.pdlp_status = meta[2];
  std::fclose(f);
  return I;
}
