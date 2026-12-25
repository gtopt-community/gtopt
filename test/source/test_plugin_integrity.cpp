// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_plugin_integrity.cpp
 * @brief     ELF build-id inspection, build-id manifest and the plugin
 *            integrity policy (build-id / build tag / solver version)
 * @date      2026-11-25
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <dlfcn.h>
#include <doctest/doctest.h>
#include <gtopt/build_info.hpp>
#include <gtopt/plugin_integrity.hpp>
#include <gtopt/solver_registry.hpp>
#include <unistd.h>

// The ELF reader tests need an ELF host (glibc); macOS has neither
// header and read_elf_identity() reports "not available" there.
#if __has_include(<elf.h>) && __has_include(<gnu/libc-version.h>)
#  include <elf.h>
#  include <gnu/libc-version.h>
#  include <link.h>
#  define PI_ELF_HOST 1
#else
#  define PI_ELF_HOST 0
#endif

#include "config_test_helpers.hpp"
#include "log_capture.hpp"

using namespace gtopt;

namespace
{

/// Fresh empty directory under the system temp dir.
std::filesystem::path pi_make_tmp_dir(std::string_view tag)
{
  const auto dir = std::filesystem::temp_directory_path()
      / std::format("gtopt_pi_{}_{}", tag, ::getpid());
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  return dir;
}

void pi_write_file(const std::filesystem::path& p, std::string_view text)
{
  std::ofstream out(p, std::ios::binary);
  out << text;
}

#if PI_ELF_HOST
/// `readelf -n <file>` build-id, or "" when readelf is unavailable.
std::string pi_readelf_build_id(const std::filesystem::path& file)
{
  const auto cmd = std::format("readelf -n '{}' 2>/dev/null", file.string());
  // Test-only: a fixed readelf command line on a path we built ourselves.
  // NOLINTNEXTLINE(cert-env33-c,bugprone-command-processor)
  std::unique_ptr<FILE, int (*)(FILE*)> pipe(::popen(cmd.c_str(), "r"),
                                             ::pclose);
  if (!pipe) {
    return {};
  }
  std::string text;
  std::array<char, 512> buf {};
  while (std::fgets(buf.data(), static_cast<int>(buf.size()), pipe.get())
         != nullptr)
  {
    text += buf.data();
  }
  const auto pos = text.find("Build ID:");
  if (pos == std::string::npos) {
    return {};
  }
  auto rest = text.substr(pos + 9);
  const auto b = rest.find_first_not_of(" \t");
  const auto e = rest.find_first_of(" \t\r\n", b);
  return rest.substr(b, e - b);
}

/// A function that certainly lives in the test executable.
int pi_anchor_function()
{
  return 42;
}

#endif  // PI_ELF_HOST

}  // namespace

#if PI_ELF_HOST
TEST_CASE("read_elf_identity - test executable build-id")  // NOLINT
{
  const std::filesystem::path self = "/proc/self/exe";
  const auto id = read_elf_identity(self);
  REQUIRE(id.has_value());
  // Every toolchain we build with emits a GNU build-id note.
  CHECK(id->build_id.size() >= 16);
  CHECK(id->build_id.size() % 2 == 0);

  SUBCASE("matches the in-memory note of the running program")
  {
    const auto obj = find_loaded_object(
        reinterpret_cast<const void*>(&pi_anchor_function));  // NOLINT
    REQUIRE(obj.has_value());
    CHECK(obj.value_or(LoadedObject {}).is_main_program);
    CHECK(obj.value_or(LoadedObject {}).build_id == id->build_id);
    CHECK(obj.value_or(LoadedObject {}).path
          == std::filesystem::canonical(self));
  }

  SUBCASE("matches readelf -n when readelf is available")
  {
    // Canonical path: /proc/self/exe inside readelf is readelf itself.
    const auto expected = pi_readelf_build_id(std::filesystem::canonical(self));
    if (!expected.empty()) {
      CHECK(id->build_id == expected);
    }
  }
}

TEST_CASE("find_loaded_object - shared library and null")  // NOLINT
{
  CHECK_FALSE(find_loaded_object(nullptr).has_value());

  // gnu_get_libc_version lives in libc: the object must be a shared
  // library with a real path, not the main program.  (Not dl_iterate_phdr:
  // ASan/TSan intercept it, so its address is in the main program.)
  const auto libc = find_loaded_object(
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
      reinterpret_cast<const void*>(&::gnu_get_libc_version));
  REQUIRE(libc.has_value());
  const auto obj = libc.value_or(LoadedObject {});
  CHECK_FALSE(obj.is_main_program);
  CHECK(obj.path.filename().string().contains("libc"));
  const auto on_disk = read_elf_identity(obj.path);
  REQUIRE(on_disk.has_value());
  CHECK(on_disk.value_or(ElfIdentity {}).build_id == obj.build_id);
  CHECK(on_disk.value_or(ElfIdentity {}).soname.starts_with("libc.so"));
}

TEST_CASE("find_loaded_object_dladdr agrees with the ELF form")  // NOLINT
{
  // The dladdr form is what macOS uses (no ELF there): path and main
  // program flag must match dl_iterate_phdr's; it has no build-id.
  CHECK_FALSE(find_loaded_object_dladdr(nullptr).has_value());
  for (const auto* addr :
       {
           // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
           reinterpret_cast<const void*>(&pi_anchor_function),
           // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
           reinterpret_cast<const void*>(&::gnu_get_libc_version),
       })
  {
    const auto elf = find_loaded_object(addr);
    const auto dl = find_loaded_object_dladdr(addr);
    REQUIRE(elf.has_value());
    REQUIRE(dl.has_value());
    const auto e = elf.value_or(LoadedObject {});
    const auto d = dl.value_or(LoadedObject {});
    CHECK(d.path == e.path);
    CHECK(d.is_main_program == e.is_main_program);
    CHECK(d.build_id.empty());
  }
}

TEST_CASE("read_elf_identity - errors")  // NOLINT
{
  const auto dir = pi_make_tmp_dir("elf");
  CHECK_FALSE(read_elf_identity(dir / "missing.so").has_value());
  pi_write_file(dir / "text.so", "this is not an ELF file at all");
  const auto r = read_elf_identity(dir / "text.so");
  REQUIRE_FALSE(r.has_value());
  CHECK(r.error().contains("not an ELF"));
  std::filesystem::remove_all(dir);
}

TEST_CASE("read_elf_identity - hostile note alignment terminates")  // NOLINT
{
  // Regression (fuzz/fuzz_elf_identity): a PT_NOTE with a garbage p_align
  // made the note walker wrap around to earlier offsets (endless loop).
  struct Image
  {
    Elf64_Ehdr eh;
    Elf64_Phdr ph;
    Elf64_Nhdr nh;
    std::array<char, 4> name;
    std::array<unsigned char, 4> desc;
  };
  Image img {};
  std::ranges::copy(std::string_view {ELFMAG, SELFMAG},
                    std::begin(img.eh.e_ident));
  img.eh.e_ident[EI_CLASS] = ELFCLASS64;
  img.eh.e_ident[EI_DATA] = ELFDATA2LSB;
  img.eh.e_ident[EI_VERSION] = EV_CURRENT;
  img.eh.e_type = ET_DYN;
  img.eh.e_machine = EM_X86_64;
  img.eh.e_version = EV_CURRENT;
  img.eh.e_phoff = offsetof(Image, ph);
  img.eh.e_ehsize = sizeof(Elf64_Ehdr);
  img.eh.e_phentsize = sizeof(Elf64_Phdr);
  img.eh.e_phnum = 1;
  img.ph.p_type = PT_NOTE;
  img.ph.p_offset = offsetof(Image, nh);
  img.ph.p_filesz = sizeof(Image) - offsetof(Image, nh);
  // Not a power of two: align_up() wrapped to offset 0 and walked back.
  img.ph.p_align = ~std::uint64_t {0xF};
  img.nh.n_namesz = 4;
  img.nh.n_descsz = 4;
  img.nh.n_type = NT_GNU_BUILD_ID;
  img.name = {'G', 'N', 'U', '\0'};
  img.desc = {0xde, 0xad, 0xbe, 0xef};

  const auto dir = pi_make_tmp_dir("elf_align");
  const auto path = dir / "hostile.so";
  {
    std::ofstream out(path, std::ios::binary);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    out.write(reinterpret_cast<const char*>(&img), sizeof(img));
  }
  const auto id = read_elf_identity(path);
  REQUIRE(id.has_value());
  // The out-of-spec alignment is read as 4, which this image satisfies.
  CHECK(id.value_or(ElfIdentity {}).build_id == "deadbeef");
  std::filesystem::remove_all(dir);
}

TEST_CASE("read_elf_identity - wrapping string table offset")  // NOLINT
{
  // Regression: `strtab_vaddr - p_vaddr + p_offset` wrapped around 2^64 to
  // a chosen file offset; hostile p_vaddr + p_filesz could wrap too.  The
  // reader must refuse such a PT_LOAD (no SONAME), not read elsewhere.
  struct Image
  {
    Elf64_Ehdr eh;
    std::array<Elf64_Phdr, 2> ph;
    std::array<Elf64_Dyn, 4> dyn;
    std::array<char, 16> strtab;
  };
  Image img {};
  std::ranges::copy(std::string_view {ELFMAG, SELFMAG},
                    std::begin(img.eh.e_ident));
  img.eh.e_ident[EI_CLASS] = ELFCLASS64;
  img.eh.e_ident[EI_DATA] = ELFDATA2LSB;
  img.eh.e_ident[EI_VERSION] = EV_CURRENT;
  img.eh.e_type = ET_DYN;
  img.eh.e_machine = EM_X86_64;
  img.eh.e_version = EV_CURRENT;
  img.eh.e_phoff = offsetof(Image, ph);
  img.eh.e_ehsize = sizeof(Elf64_Ehdr);
  img.eh.e_phentsize = sizeof(Elf64_Phdr);
  img.eh.e_phnum = 2;
  constexpr std::uint64_t delta = std::uint64_t {1} << 63U;
  img.ph[0].p_type = PT_DYNAMIC;
  img.ph[0].p_offset = offsetof(Image, dyn);
  img.ph[0].p_filesz = sizeof(img.dyn);
  img.ph[1].p_type = PT_LOAD;
  img.ph[1].p_vaddr = 0;
  img.ph[1].p_filesz = ~std::uint64_t {0};
  // p_offset + delta == offsetof(strtab) only modulo 2^64.
  img.ph[1].p_offset = offsetof(Image, strtab) + delta;
  img.dyn[0].d_tag = DT_STRTAB;
  // NOLINTBEGIN(cppcoreguidelines-pro-type-union-access)
  img.dyn[0].d_un.d_ptr = delta;
  img.dyn[1].d_tag = DT_STRSZ;
  img.dyn[1].d_un.d_val = img.strtab.size();
  img.dyn[2].d_tag = DT_SONAME;
  img.dyn[2].d_un.d_val = 1;
  img.dyn[3].d_tag = DT_NULL;
  std::ranges::copy(std::string_view {"\0libevil.so\0", 12},
                    img.strtab.begin());

  const auto dir = pi_make_tmp_dir("elf_wrap");
  const auto path = dir / "wrap.so";
  {
    std::ofstream out(path, std::ios::binary);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    out.write(reinterpret_cast<const char*>(&img), sizeof(img));
  }
  const auto id = read_elf_identity(path);
  REQUIRE(id.has_value());
  CHECK(id.value_or(ElfIdentity {}).soname.empty());

  // Control: the same image with a sane PT_LOAD does yield the SONAME.
  img.ph[1].p_filesz = 0x100;
  img.ph[1].p_offset = offsetof(Image, strtab);
  img.dyn[0].d_un.d_ptr = 0;
  // NOLINTEND(cppcoreguidelines-pro-type-union-access)
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    out.write(reinterpret_cast<const char*>(&img), sizeof(img));
  }
  const auto ok = read_elf_identity(path);
  REQUIRE(ok.has_value());
  CHECK(ok.value_or(ElfIdentity {}).soname == "libevil.so");
  std::filesystem::remove_all(dir);
}
#endif  // PI_ELF_HOST

// ── Mach-O identity (macOS plugins; parsed on every host) ─────────────────

namespace
{

void pi_put_u32(std::vector<std::byte>& out, std::uint32_t v)
{
  for (unsigned shift = 0; shift < 32; shift += 8) {
    out.push_back(static_cast<std::byte>((v >> shift) & 0xffU));
  }
}

/// A minimal 64-bit Mach-O dylib image: header, LC_ID_DYLIB @p name and
/// LC_UUID 00 11 22 .. ff (load commands padded to 8 bytes).
std::vector<std::byte> pi_macho_image(std::string_view name, bool with_uuid)
{
  std::vector<std::byte> cmds;
  // LC_ID_DYLIB: cmd, cmdsize, name offset 24, timestamp, versions, name.
  const auto id_size =
      static_cast<std::uint32_t>((24 + name.size() + 1 + 7) / 8 * 8);
  pi_put_u32(cmds, 0xdU);
  pi_put_u32(cmds, id_size);
  pi_put_u32(cmds, 24);
  pi_put_u32(cmds, 2);
  pi_put_u32(cmds, 0x10000U);
  pi_put_u32(cmds, 0x10000U);
  for (const char c : name) {
    cmds.push_back(static_cast<std::byte>(c));
  }
  cmds.resize(cmds.size() + (id_size - 24 - name.size()), std::byte {0});
  std::uint32_t ncmds = 1;
  if (with_uuid) {
    pi_put_u32(cmds, 0x1bU);
    pi_put_u32(cmds, 24);
    for (unsigned i = 0; i < 16; ++i) {
      cmds.push_back(static_cast<std::byte>(i * 0x11U));
    }
    ++ncmds;
  }
  std::vector<std::byte> image;
  pi_put_u32(image, 0xfeedfacfU);  // MH_MAGIC_64
  pi_put_u32(image, 0x0100000cU);  // CPU_TYPE_ARM64
  pi_put_u32(image, 0);
  pi_put_u32(image, 6);  // MH_DYLIB
  pi_put_u32(image, ncmds);
  pi_put_u32(image, static_cast<std::uint32_t>(cmds.size()));
  pi_put_u32(image, 0);
  pi_put_u32(image, 0);
  image.insert(image.end(), cmds.begin(), cmds.end());
  return image;
}

}  // namespace

TEST_CASE("parse_macho_identity - install name and LC_UUID")  // NOLINT
{
  const std::string name = "/opt/homebrew/opt/highs/lib/libhighs.1.16.dylib";
  const auto image = pi_macho_image(name, /*with_uuid=*/true);
  const auto id = parse_macho_identity(image);
  REQUIRE(id.has_value());
  const auto v = id.value_or(MachOIdentity {});
  CHECK(v.install_name == name);
  // Same spelling as the build-time record (otool's uuid, no dashes).
  CHECK(v.uuid == "00112233445566778899aabbccddeeff");

  SUBCASE("trailing file content is ignored")
  {
    auto longer = image;
    longer.resize(longer.size() + 4096, std::byte {0x5a});
    CHECK(parse_macho_identity(longer).value_or(MachOIdentity {}).uuid
          == v.uuid);
  }

  SUBCASE("no LC_UUID: empty id, install name kept")
  {
    const auto r = parse_macho_identity(pi_macho_image("@rpath/libx.dylib",
                                                       /*with_uuid=*/false));
    REQUIRE(r.has_value());
    CHECK(r.value_or(MachOIdentity {}).uuid.empty());
    CHECK(r.value_or(MachOIdentity {}).install_name == "@rpath/libx.dylib");
  }
}

TEST_CASE("parse_macho_identity - malformed images are errors")  // NOLINT
{
  const auto good = pi_macho_image("libh.dylib", /*with_uuid=*/true);

  SUBCASE("short buffer")
  {
    CHECK_FALSE(parse_macho_identity(std::span(good).first(16)).has_value());
    CHECK_FALSE(parse_macho_identity({}).has_value());
  }

  SUBCASE("ELF magic is not Mach-O")
  {
    auto elf = good;
    elf[0] = std::byte {0x7f};
    elf[1] = std::byte {'E'};
    elf[2] = std::byte {'L'};
    elf[3] = std::byte {'F'};
    const auto r = parse_macho_identity(elf);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("not a 64-bit"));
  }

  SUBCASE("sizeofcmds past the end")
  {
    auto bad = good;
    bad[20] = std::byte {0xff};
    bad[21] = std::byte {0xff};
    CHECK_FALSE(parse_macho_identity(bad).has_value());
  }

  SUBCASE("a load command larger than the commands")
  {
    auto bad = good;
    bad[32 + 4] = std::byte {0xff};  // cmdsize of LC_ID_DYLIB
    bad[32 + 5] = std::byte {0x7f};
    const auto r = parse_macho_identity(bad);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("bad size"));
  }

  SUBCASE("ncmds beyond sizeofcmds: truncated, never read past it")
  {
    auto bad = good;
    bad[16] = std::byte {9};
    const auto r = parse_macho_identity(bad);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("truncated"));
  }

  SUBCASE("install name without NUL stops at the command end")
  {
    auto open = pi_macho_image("abcdefgh", /*with_uuid=*/false);
    // 24 + 8 + 1 -> padded to 40: fill the padding with non-NUL bytes.
    for (std::size_t i = 32 + 24 + 8; i < 32 + 40; ++i) {
      open[i] = std::byte {'z'};
    }
    const auto r = parse_macho_identity(open);
    REQUIRE(r.has_value());
    CHECK(r.value_or(MachOIdentity {}).install_name == "abcdefghzzzzzzzz");
  }
}

namespace
{

void pi_put_be32(std::vector<std::byte>& out, std::uint32_t v)
{
  for (int shift = 24; shift >= 0; shift -= 8) {
    out.push_back(
        static_cast<std::byte>((v >> static_cast<unsigned>(shift)) & 0xffU));
  }
}

void pi_write_bytes(const std::filesystem::path& p,
                    const std::vector<std::byte>& bytes)
{
  std::ofstream out(p, std::ios::binary);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  out.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
}

/// A universal file: an x86_64 slice with @p other, then an arm64 slice
/// with @p arm64 (each at a 4096-aligned offset).
std::vector<std::byte> pi_fat_image(const std::vector<std::byte>& other,
                                    const std::vector<std::byte>& arm64)
{
  std::vector<std::byte> out;
  pi_put_be32(out, 0xcafebabeU);
  pi_put_be32(out, 2);
  const std::uint32_t off1 = 4096;
  const std::uint32_t off2 = 8192;
  for (const auto& [cpu, off, size] :
       {std::tuple {0x01000007U, off1, other.size()},
        std::tuple {0x0100000cU, off2, arm64.size()}})
  {
    pi_put_be32(out, cpu);
    pi_put_be32(out, 0);
    pi_put_be32(out, off);
    pi_put_be32(out, static_cast<std::uint32_t>(size));
    pi_put_be32(out, 12);
  }
  out.resize(off1, std::byte {0});
  out.insert(out.end(), other.begin(), other.end());
  out.resize(off2, std::byte {0});
  out.insert(out.end(), arm64.begin(), arm64.end());
  return out;
}

}  // namespace

TEST_CASE("read_macho_identity / read_file_build_id - plugin files")  // NOLINT
{
  // The plugin file's own id on macOS: its LC_UUID, as the build-id
  // manifest written by PluginBuildIdManifest.cmake (otool -l) records it.
  const auto dir = pi_make_tmp_dir("macho_file");
  const auto image =
      pi_macho_image("@rpath/libgtopt_solver_x.so", /*with_uuid=*/true);

  SUBCASE("thin image")
  {
    const auto f = dir / "thin.so";
    pi_write_bytes(f, image);
    const auto id = read_macho_identity(f);
    REQUIRE(id.has_value());
    CHECK(id.value_or(MachOIdentity {}).uuid
          == "00112233445566778899aabbccddeeff");
    CHECK(read_file_build_id(f).value_or("")
          == "00112233445566778899aabbccddeeff");
    // The manifest check then compares it like an ELF build-id.
    const auto ok = check_plugin_build_id(
        f.string(),
        std::string_view {"00112233445566778899aabbccddeeff"},
        std::string_view {"00112233445566778899aabbccddeeff"},
        PluginIntegrityPolicy {.mode = PluginCheckMode::error});
    CHECK(ok.status == "match");
    const auto bad = check_plugin_build_id(
        f.string(),
        std::string_view {"deadbeefdeadbeefdeadbeefdeadbeef"},
        std::string_view {"00112233445566778899aabbccddeeff"},
        PluginIntegrityPolicy {.mode = PluginCheckMode::error});
    CHECK(bad.verdict == IntegrityVerdict::refuse);
  }

  SUBCASE("universal file: the slice of the requested CPU type")
  {
    auto other = pi_macho_image("@rpath/other.so", /*with_uuid=*/false);
    const auto f = dir / "fat.so";
    pi_write_bytes(f, pi_fat_image(other, image));
    CHECK(read_macho_identity(f, 0x0100000cU).value_or(MachOIdentity {}).uuid
          == "00112233445566778899aabbccddeeff");
    const auto x86 = read_macho_identity(f, 0x01000007U);
    REQUIRE(x86.has_value());
    CHECK(x86.value_or(MachOIdentity {}).install_name == "@rpath/other.so");
    CHECK(x86.value_or(MachOIdentity {}).uuid.empty());
    const auto none = read_macho_identity(f, 0x12345678U);
    REQUIRE_FALSE(none.has_value());
    CHECK(none.error().contains("without a slice"));
  }

  SUBCASE("truncated, foreign or missing files are errors")
  {
    const auto cut = dir / "cut.so";
    pi_write_bytes(cut,
                   std::vector<std::byte>(image.begin(), image.begin() + 40));
    CHECK_FALSE(read_macho_identity(cut).has_value());
    const auto text = dir / "text.so";
    pi_write_file(text, "not a binary at all, just some text\n");
    CHECK_FALSE(read_macho_identity(text).has_value());
    CHECK_FALSE(read_file_build_id(text).has_value());
    CHECK_FALSE(read_macho_identity(dir / "missing.so").has_value());
    auto huge = image;
    huge[20] = std::byte {0};
    huge[21] = std::byte {0};
    huge[22] = std::byte {0};
    huge[23] = std::byte {0x40};  // sizeofcmds = 1 GiB
    const auto h = dir / "huge.so";
    pi_write_bytes(h, huge);
    const auto r = read_macho_identity(h);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("too large"));
  }

  std::filesystem::remove_all(dir);
}

#ifdef __APPLE__
TEST_CASE("find_loaded_object_dladdr reads the Mach-O LC_UUID")  // NOLINT
{
  // libSystem's getpid: the image header in the dyld shared cache still
  // carries LC_ID_DYLIB and LC_UUID.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  const auto obj =
      find_loaded_object_dladdr(reinterpret_cast<const void*>(&::getpid));
  REQUIRE(obj.has_value());
  const auto o = obj.value_or(LoadedObject {});
  CHECK(o.build_id.size() == 32);
  CHECK(o.soname.starts_with("/usr/lib/"));
  CHECK_FALSE(o.is_main_program);
}
#endif

TEST_CASE("parse_build_id_manifest")  // NOLINT
{
  const std::string id = "0123456789abcdef0123456789abcdef01234567";
  CHECK(parse_build_id_manifest(id).value_or("") == id);
  CHECK(
      parse_build_id_manifest(id + "  libgtopt_solver_highs.so\n").value_or("")
      == id);
  CHECK(parse_build_id_manifest("  \t" + id + "\n").value_or("") == id);
  CHECK(parse_build_id_manifest("0123456789ABCDEF0123456789ABCDEF").value_or("")
        == "0123456789abcdef0123456789abcdef");
  CHECK_FALSE(parse_build_id_manifest("").has_value());
  CHECK_FALSE(parse_build_id_manifest("   \n").has_value());
  CHECK_FALSE(parse_build_id_manifest("abcd").has_value());  // too short
  CHECK_FALSE(parse_build_id_manifest("0123456789abcdef0").has_value());  // odd
  CHECK_FALSE(
      parse_build_id_manifest("0123456789abcdefXY23456789abcdef").has_value());
}

TEST_CASE("read_build_id_manifest - sidecar next to the plugin")  // NOLINT
{
  const auto dir = pi_make_tmp_dir("manifest");
  const auto plugin = dir / "libgtopt_solver_fake.so";
  pi_write_file(plugin, "x");
  CHECK_FALSE(read_build_id_manifest(plugin).has_value());

  auto sidecar = plugin;
  sidecar += k_build_id_manifest_suffix;
  pi_write_file(sidecar,
                "00112233445566778899aabbccddeeff  libgtopt_solver_fake.so\n");
  CHECK(read_build_id_manifest(plugin).value_or("")
        == "00112233445566778899aabbccddeeff");

  pi_write_file(sidecar, "garbage\n");
  CHECK_FALSE(read_build_id_manifest(plugin).has_value());
  std::filesystem::remove_all(dir);
}

TEST_CASE("parse_plugin_check_mode")  // NOLINT
{
  CHECK(parse_plugin_check_mode("warning") == PluginCheckMode::warning);
  CHECK(parse_plugin_check_mode("WARN") == PluginCheckMode::warning);
  CHECK(parse_plugin_check_mode("error") == PluginCheckMode::error);
  CHECK(parse_plugin_check_mode("Error") == PluginCheckMode::error);
  CHECK_FALSE(parse_plugin_check_mode("strict").has_value());
  CHECK_FALSE(parse_plugin_check_mode("").has_value());
  CHECK(to_string(PluginCheckMode::error) == "error");
  CHECK(to_string(PluginCheckMode::warning) == "warning");
}

TEST_CASE("integrity_finding follows the mode")  // NOLINT
{
  const auto w =
      integrity_finding("x", "Something.", {.mode = PluginCheckMode::warning});
  CHECK(w.verdict == IntegrityVerdict::warn);
  CHECK(w.status == "x");
  CHECK(w.message.starts_with("Something."));
  CHECK(w.message.contains("--plugin-check=error"));
  const auto e =
      integrity_finding("x", "Something.", {.mode = PluginCheckMode::error});
  CHECK(e.verdict == IntegrityVerdict::refuse);
  CHECK(e.message.contains("--plugin-check=warning"));
}

TEST_CASE("check_plugin_build_id policy")  // NOLINT
{
  const PluginIntegrityPolicy warn {.mode = PluginCheckMode::warning};
  const PluginIntegrityPolicy err {.mode = PluginCheckMode::error};
  const std::string a = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
  const std::string b = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";

  SUBCASE("match is ok in both modes")
  {
    for (const auto& p : {warn, err}) {
      const auto d = check_plugin_build_id("p.so", a, a, p);
      CHECK(d.verdict == IntegrityVerdict::ok);
      CHECK(d.status == "match");
    }
  }
  SUBCASE("mismatch: warning mode warns, error mode refuses")
  {
    const auto d = check_plugin_build_id("p.so", a, b, warn);
    CHECK(d.verdict == IntegrityVerdict::warn);
    CHECK(d.status == "MISMATCH");
    CHECK(d.message.contains("bbbbbbbbbbbb"));  // short file id
    CHECK(d.message.contains("aaaaaaaaaaaa"));  // short manifest id
    CHECK(check_plugin_build_id("p.so", a, b, err).verdict
          == IntegrityVerdict::refuse);
  }
  SUBCASE("no manifest")
  {
    CHECK(check_plugin_build_id("p.so", std::nullopt, a, warn).verdict
          == IntegrityVerdict::warn);
    CHECK(check_plugin_build_id("p.so", std::nullopt, a, warn).status
          == "no manifest");
    CHECK(check_plugin_build_id("p.so", std::nullopt, a, err).verdict
          == IntegrityVerdict::refuse);
  }
  SUBCASE("no build-id in the file")
  {
    CHECK(check_plugin_build_id("p.so", a, std::nullopt, warn).verdict
          == IntegrityVerdict::warn);
    CHECK(check_plugin_build_id("p.so", a, std::nullopt, err).verdict
          == IntegrityVerdict::refuse);
  }
}

TEST_CASE("check_plugin_build_tag policy")  // NOLINT
{
  const PluginIntegrityPolicy warn {.mode = PluginCheckMode::warning};
  const PluginIntegrityPolicy err {.mode = PluginCheckMode::error};
  CHECK(check_plugin_build_tag("p", "v1+abc", "v1+abc", err).verdict
        == IntegrityVerdict::ok);
  const auto d = check_plugin_build_tag("p", "v1+abc", "v0+zzz", warn);
  CHECK(d.verdict == IntegrityVerdict::warn);
  CHECK(d.status == "differs");
  CHECK(d.message.contains("v0+zzz"));
  CHECK(d.message.contains("v1+abc"));
  CHECK(check_plugin_build_tag("p", "v1+abc", "v0+zzz", err).verdict
        == IntegrityVerdict::refuse);
  CHECK(check_plugin_build_tag("p", "v1+abc", std::nullopt, warn).verdict
        == IntegrityVerdict::warn);
  CHECK(check_plugin_build_tag("p", "v1+abc", std::nullopt, err).verdict
        == IntegrityVerdict::refuse);
}

TEST_CASE("check_solver_version policy")  // NOLINT
{
  const PluginIntegrityPolicy warn {.mode = PluginCheckMode::warning};
  const PluginIntegrityPolicy err {.mode = PluginCheckMode::error};
  const SolverVersion v1_16_0 {.major = 1, .minor = 16, .patch = 0};
  const SolverVersion v1_16_1 {.major = 1, .minor = 16, .patch = 1};
  const SolverVersion v1_10_0 {.major = 1, .minor = 10, .patch = 0};
  const SolverVersion unknown {};
  constexpr std::string_view lib = "/home/u/.local/lib/libhighs.so.1";

  SUBCASE("equal")
  {
    const auto d = check_solver_version(
        "highs", v1_16_0, v1_16_0, /*statically_linked=*/false, lib, err);
    CHECK(d.verdict == IntegrityVerdict::ok);
    CHECK(d.status == "match");
  }
  SUBCASE("minor mismatch names both versions and the path")
  {
    const auto d = check_solver_version(
        "highs", v1_16_0, v1_10_0, /*statically_linked=*/false, lib, warn);
    CHECK(d.verdict == IntegrityVerdict::warn);
    CHECK(d.message.contains("1.16.0"));
    CHECK(d.message.contains("1.10.0"));
    CHECK(d.message.contains(lib));
    CHECK(check_solver_version(
              "highs", v1_16_0, v1_10_0, /*statically_linked=*/false, lib, err)
              .verdict
          == IntegrityVerdict::refuse);
  }
  SUBCASE("major mismatch")
  {
    const SolverVersion v2 {.major = 2, .minor = 16, .patch = 0};
    CHECK(check_solver_version(
              "highs", v1_16_0, v2, /*statically_linked=*/false, lib, err)
              .verdict
          == IntegrityVerdict::refuse);
  }
  SUBCASE("patch-only difference is ok, never refused")
  {
    const auto d = check_solver_version(
        "highs", v1_16_0, v1_16_1, /*statically_linked=*/false, lib, err);
    CHECK(d.verdict == IntegrityVerdict::ok);
    CHECK(d.status == "patch differs");
    CHECK(d.message.contains("1.16.1"));
  }
  SUBCASE("versions not reported: static / unchecked")
  {
    const auto s = check_solver_version(
        "cplex", v1_16_0, unknown, /*statically_linked=*/true, "", err);
    CHECK(s.verdict == IntegrityVerdict::ok);
    CHECK(s.status == "static");
    const auto u = check_solver_version(
        "cbc", v1_16_0, unknown, /*statically_linked=*/false, lib, err);
    CHECK(u.verdict == IntegrityVerdict::ok);
    CHECK(u.status == "unchecked");
  }
}

TEST_CASE("check_runpath_shadowing policy")  // NOLINT
{
  const PluginIntegrityPolicy warn {.mode = PluginCheckMode::warning};
  const PluginIntegrityPolicy err {.mode = PluginCheckMode::error};
  const std::filesystem::path loaded = "/home/u/.local/lib/libhighs.so.1";
  const std::filesystem::path wanted = "/opt/highs/lib/libhighs.so.1.16.0";

  CHECK(check_runpath_shadowing("highs", loaded, "", "", err).verdict
        == IntegrityVerdict::ok);
  CHECK(check_runpath_shadowing("highs", wanted, wanted, "", err).verdict
        == IntegrityVerdict::ok);
  const auto d = check_runpath_shadowing(
      "highs", loaded, wanted, "/home/u/.local/lib", warn);
  CHECK(d.verdict == IntegrityVerdict::warn);
  CHECK(d.status == "shadowed");
  CHECK(d.message.contains(loaded.string()));
  CHECK(d.message.contains(wanted.string()));
  CHECK(d.message.contains("LD_LIBRARY_PATH=/home/u/.local/lib"));
  CHECK(check_runpath_shadowing("highs", loaded, wanted, "", err).verdict
        == IntegrityVerdict::refuse);
}

TEST_CASE("SolverVersion::str")  // NOLINT
{
  CHECK(SolverVersion {.major = 22, .minor = 1, .patch = 1}.str() == "22.1.1");
  CHECK(SolverVersion {.major = 9, .minor = 1}.str() == "9.1");
  CHECK(SolverVersion {}.str() == "unknown");
}

TEST_CASE("plugin check mode: compiled-in default")  // NOLINT
{
  // The CMake option GTOPT_PLUGIN_CHECK_DEFAULT (default "error") reaches
  // the code through the generated <gtopt/plugin_check_default.hpp>.
  CHECK((k_plugin_check_default_name == "error"
         || k_plugin_check_default_name == "warning"));
  CHECK(to_string(k_default_plugin_check_mode) == k_plugin_check_default_name);
  // A default-constructed policy uses the compiled-in default.
  CHECK(PluginIntegrityPolicy {}.mode == k_default_plugin_check_mode);
#ifdef GTOPT_TEST_PLUGIN_CHECK_DEFAULT
  // The value CMake configured for this tree is the one compiled in.
  CHECK(k_plugin_check_default_name
        == std::string_view {GTOPT_TEST_PLUGIN_CHECK_DEFAULT});
  if (std::string_view {GTOPT_TEST_PLUGIN_CHECK_DEFAULT} == "error") {
    CHECK(k_default_plugin_check_mode == PluginCheckMode::error);
  }
#endif
}

TEST_CASE("plugin check mode: precedence CLI > env > default")  // NOLINT
{
  const test::config::ScopedEnv env {"GTOPT_PLUGIN_CHECK", std::nullopt};
  // Standard trust: strict would force 'error' over every source.
  const test::config::ScopedEnv trust {"GTOPT_PLUGIN_TRUST", "standard"};
  SolverRegistry::set_plugin_check_mode(std::nullopt);

  SUBCASE("nothing set: the compiled-in default")
  {
    CHECK_FALSE(plugin_check_mode_from_env().has_value());
    CHECK(PluginIntegrityPolicy::from_env().mode
          == k_default_plugin_check_mode);
    CHECK(SolverRegistry::plugin_check_policy().mode
          == k_default_plugin_check_mode);
    const auto [mode, source] = SolverRegistry::effective_plugin_check();
    CHECK(mode == k_default_plugin_check_mode);
    CHECK(source == PluginCheckSource::compiled_default);
    CHECK(describe_plugin_check(mode, source)
          == std::format("plugin check: {} (compiled default)",
                         k_plugin_check_default_name));
  }

  SUBCASE("empty or unparsable env: the compiled-in default")
  {
    env.set("");
    CHECK(SolverRegistry::effective_plugin_check().second
          == PluginCheckSource::compiled_default);
    env.set("bogus");
    CHECK_FALSE(plugin_check_mode_from_env().has_value());
    CHECK(PluginIntegrityPolicy::from_env().mode
          == k_default_plugin_check_mode);
    CHECK(SolverRegistry::effective_plugin_check()
          == std::pair {k_default_plugin_check_mode,
                        PluginCheckSource::compiled_default});
  }

  SUBCASE("env beats the default (both values)")
  {
    for (const auto m : {PluginCheckMode::warning, PluginCheckMode::error}) {
      env.set(std::string(to_string(m)));
      CHECK(PluginIntegrityPolicy::from_env().mode == m);
      CHECK(SolverRegistry::plugin_check_policy().mode == m);
      CHECK(SolverRegistry::effective_plugin_check()
            == std::pair {m, PluginCheckSource::environment});
    }
    env.set("warning");
    CHECK(describe_plugin_check(PluginCheckMode::warning,
                                PluginCheckSource::environment)
          == std::format("plugin check: warning (from $GTOPT_PLUGIN_CHECK; "
                         "compiled default: {})",
                         k_plugin_check_default_name));
  }

  SUBCASE("CLI beats env and default")
  {
    env.set("error");
    SolverRegistry::set_plugin_check_mode(PluginCheckMode::warning);
    CHECK(SolverRegistry::plugin_check_policy().mode
          == PluginCheckMode::warning);
    CHECK(SolverRegistry::effective_plugin_check()
          == std::pair {PluginCheckMode::warning,
                        PluginCheckSource::command_line});

    env.set("warning");
    SolverRegistry::set_plugin_check_mode(PluginCheckMode::error);
    CHECK(SolverRegistry::plugin_check_policy().mode == PluginCheckMode::error);
    CHECK(describe_plugin_check(PluginCheckMode::error,
                                PluginCheckSource::command_line)
              .starts_with("plugin check: error (from --plugin-check"));

    // Clearing the override falls back to the environment.
    SolverRegistry::set_plugin_check_mode(std::nullopt);
    CHECK(SolverRegistry::plugin_check_policy().mode
          == PluginCheckMode::warning);
  }

  SolverRegistry::set_plugin_check_mode(std::nullopt);
}

TEST_CASE("resolve_in_runpath")  // NOLINT
{
  const auto dir = pi_make_tmp_dir("runpath");
  std::filesystem::create_directories(dir / "lib");
  pi_write_file(dir / "lib" / "libfake.so.1", "x");

  const auto canon = std::filesystem::canonical(dir / "lib" / "libfake.so.1");
  CHECK(resolve_in_runpath("libfake.so.1", {"/nonexistent", "$ORIGIN/lib"}, dir)
        == canon);
  CHECK(resolve_in_runpath("libfake.so.1", {"${ORIGIN}/lib"}, dir) == canon);
  CHECK(resolve_in_runpath("libfake.so.1", {"/nonexistent"}, dir).empty());
  CHECK(resolve_in_runpath("", {"$ORIGIN/lib"}, dir).empty());
  std::filesystem::remove_all(dir);
}

TEST_CASE("origin_dependencies")  // NOLINT
{
  const auto dir = pi_make_tmp_dir("origin_deps");
  std::filesystem::create_directories(dir / "plugins");
  std::filesystem::create_directories(dir / "abs");
  pi_write_file(dir / "plugins" / "libhighs.so.1", "x");
  pi_write_file(dir / "plugins" / "libnext.so.2", "x");
  pi_write_file(dir / "abs" / "libnext.so.2", "x");
  const auto plugins = std::filesystem::canonical(dir / "plugins");
  const auto abs = std::filesystem::canonical(dir / "abs");

  SUBCASE("$ORIGIN entries give the libraries next to the plugin")
  {
    const auto got =
        origin_dependencies({"libhighs.so.1", "libspdlog.so.1.17", "libc.so.6"},
                            {"$ORIGIN", "$ORIGIN/../.."},
                            dir / "plugins");
    REQUIRE(got.size() == 1);
    CHECK(got.front() == plugins / "libhighs.so.1");
  }
  SUBCASE("${ORIGIN} spelling")
  {
    const auto got =
        origin_dependencies({"libhighs.so.1"}, {"${ORIGIN}"}, dir / "plugins");
    REQUIRE(got.size() == 1);
    CHECK(got.front() == plugins / "libhighs.so.1");
  }
  SUBCASE("an earlier absolute entry wins, as for the loader")
  {
    const auto got = origin_dependencies({"libnext.so.2", "libhighs.so.1"},
                                         {abs.string(), "$ORIGIN"},
                                         dir / "plugins");
    REQUIRE(got.size() == 1);
    CHECK(got.front() == plugins / "libhighs.so.1");
  }
  SUBCASE("a missing absolute entry falls through to $ORIGIN")
  {
    const auto got = origin_dependencies(
        {"libhighs.so.1"}, {"/nonexistent/lib", "$ORIGIN"}, dir / "plugins");
    REQUIRE(got.size() == 1);
    CHECK(got.front() == plugins / "libhighs.so.1");
  }
  SUBCASE("no $ORIGIN entry, empty origin: nothing")
  {
    CHECK(
        origin_dependencies({"libhighs.so.1"}, {abs.string()}, dir / "plugins")
            .empty());
    CHECK(origin_dependencies({"libhighs.so.1"}, {"$ORIGIN"}, {}).empty());
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("describe_solver_library")  // NOLINT
{
  SolverLibraryReport lib {.solver = "highs"};
  CHECK(describe_solver_library(lib).contains("not reported"));

  lib.reported = true;
  lib.compiled = {.major = 1, .minor = 16, .patch = 0};
  lib.runtime = {.major = 1, .minor = 16, .patch = 0};
  lib.library_path = "/opt/highs/lib/libhighs.so.1.16.0";
  lib.library_build_id = "0123456789abcdef0123";
  lib.version_check.status = "match";
  const auto s = describe_solver_library(lib);
  CHECK(s.contains("runtime 1.16.0, compiled 1.16.0 (match)"));
  CHECK(s.contains("/opt/highs/lib/libhighs.so.1.16.0"));
  CHECK(s.contains("[build-id 0123456789ab]"));

  lib.runpath_library = "/opt/other/libhighs.so.1";
  CHECK(describe_solver_library(lib).contains("SHADOWS RUNPATH"));

  lib.statically_linked = true;
  CHECK(describe_solver_library(lib).contains("statically"));

  // A library without a runtime version query (libCbc): "not reported",
  // never "unknown" (internal #1120; `cli_version` fails on "unknown").
  lib.runtime = {};
  const auto no_runtime = describe_solver_library(lib);
  CHECK(no_runtime.contains("runtime not reported, compiled 1.16.0"));
  CHECK_FALSE(no_runtime.contains("unknown"));
}

TEST_CASE("build_info build tag")  // NOLINT
{
  const auto tag = build_info().build_tag;
  CHECK_FALSE(tag.empty());
  CHECK(tag.starts_with(build_info().git_revision));
  CHECK(tag.contains('+'));
}

// ── Integration: the real HiGHS plugin of this build ──────────────────────

TEST_CASE("SolverRegistry - HiGHS plugin identity is verified")  // NOLINT
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.has_solver("highs")) {
    MESSAGE("HiGHS plugin not available - skipping");
    return;
  }
  const auto reports = reg.plugin_reports();
  const auto it = std::ranges::find(
      reports, std::string("highs"), &PluginReport::plugin_name);
  REQUIRE(it != reports.end());
  const auto& rep = *it;

  CHECK(rep.build_id.size() >= 16);
  // Built in this tree: the CMake-written manifest matches, and so does
  // the build tag.
  CHECK(rep.build_id_check.status == "match");
  CHECK(rep.build_tag_check.verdict == IntegrityVerdict::ok);
  CHECK(rep.build_tag == build_info().build_tag);

  const auto lib = std::ranges::find(
      rep.solvers, std::string("highs"), &SolverLibraryReport::solver);
  REQUIRE(lib != rep.solvers.end());
  CHECK(lib->reported);
  CHECK(lib->compiled.known());
  CHECK(lib->runtime.known());
  CHECK(lib->compiled.major == lib->runtime.major);
  CHECK(lib->compiled.minor == lib->runtime.minor);
  CHECK(lib->version_check.verdict != IntegrityVerdict::refuse);
  CHECK_FALSE(lib->statically_linked);
  CHECK(lib->library_path.filename().string().starts_with("libhighs"));
  CHECK(lib->runpath_library.empty());

  // A copy of this build's plugin next to a manifest that names another
  // build-id (tampered / replaced .so), or with no manifest at all.
  const auto make_copy = [&rep](std::string_view tag, bool with_manifest)
  {
    const auto dir = pi_make_tmp_dir(tag);
    const auto plugin_copy = dir / rep.path.filename();
    std::filesystem::copy_file(rep.path, plugin_copy);
    if (with_manifest) {
      auto sidecar = plugin_copy;
      sidecar += k_build_id_manifest_suffix;
      pi_write_file(sidecar,
                    "deadbeefdeadbeefdeadbeefdeadbeefdeadbeef  "
                        + plugin_copy.filename().string() + "\n");
    }
    return plugin_copy;
  };
  const auto refused = [&reg](const std::filesystem::path& plugin_copy)
  {
    return std::ranges::any_of(reg.load_errors(),
                               [&plugin_copy](const std::string& e)
                               {
                                 return e.contains(plugin_copy.string())
                                     && e.contains(k_plugin_refused_marker);
                               });
  };

  const test::config::ScopedEnv env {"GTOPT_PLUGIN_CHECK", std::nullopt};
  SolverRegistry::set_plugin_check_mode(std::nullopt);

  SUBCASE("error mode: a copy with a tampered manifest is refused")
  {
    const auto plugin_copy = make_copy("tamper", /*with_manifest=*/true);
    SolverRegistry::set_plugin_check_mode(PluginCheckMode::error);
    CHECK_FALSE(reg.load_plugin(plugin_copy));
    CHECK(refused(plugin_copy));
    std::filesystem::remove_all(plugin_copy.parent_path());
  }

  SUBCASE("compiled default: mismatched or missing build-id manifest")
  {
    REQUIRE(SolverRegistry::effective_plugin_check().second
            == PluginCheckSource::compiled_default);
    const auto tampered = make_copy("dflt_tamper", /*with_manifest=*/true);
    const auto missing = make_copy("dflt_missing", /*with_manifest=*/false);
    test::LogCapture logs;
    if (k_default_plugin_check_mode == PluginCheckMode::error) {
      // The default build (GTOPT_PLUGIN_CHECK_DEFAULT=error) refuses both
      // before dlopen.
      CHECK_FALSE(reg.load_plugin(tampered));
      CHECK(refused(tampered));
      CHECK_FALSE(reg.load_plugin(missing));
      CHECK(refused(missing));
    } else {
      // Duplicate of the loaded 'highs' plugin: never registered, but the
      // integrity check only warns.
      CHECK_FALSE(reg.load_plugin(tampered));
      CHECK_FALSE(refused(tampered));
      CHECK(logs.contains("Loading it anyway"));
    }
    std::filesystem::remove_all(tampered.parent_path());
    std::filesystem::remove_all(missing.parent_path());
  }

  SUBCASE("explicit warning: the same plugins only warn")
  {
    for (const auto via_env : {false, true}) {
      if (via_env) {
        env.set("warning");
      } else {
        SolverRegistry::set_plugin_check_mode(PluginCheckMode::warning);
      }
      for (const auto with_manifest : {true, false}) {
        const auto plugin_copy = make_copy(
            std::format("warn_{}_{}", via_env, with_manifest), with_manifest);
        test::LogCapture logs;
        // Not registered (a duplicate of the loaded 'highs' plugin), but
        // not refused: the integrity check only logs a warning.
        CHECK_FALSE(reg.load_plugin(plugin_copy));
        CHECK_FALSE(refused(plugin_copy));
        CHECK(logs.contains(plugin_copy.string()));
        CHECK(logs.contains("Loading it anyway"));
        // Opened but not registered: it stays mapped (never dlclose()d),
        // so hooks its dependencies installed keep valid code.
        void* still_loaded =
            ::dlopen(plugin_copy.c_str(), RTLD_NOW | RTLD_NOLOAD);
        CHECK(still_loaded != nullptr);
        if (still_loaded != nullptr) {
          ::dlclose(still_loaded);  // drop only the NOLOAD reference
        }
        std::filesystem::remove_all(plugin_copy.parent_path());
      }
      SolverRegistry::set_plugin_check_mode(std::nullopt);
      env.set(std::nullopt);
    }
  }

  SolverRegistry::set_plugin_check_mode(std::nullopt);
}
