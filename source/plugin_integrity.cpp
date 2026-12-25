/**
 * @file      plugin_integrity.cpp
 * @brief     Verify that a solver plugin is the one built with this gtopt
 * @date      2026-11-25
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <ranges>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/closed_runtime.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/platform/file_security.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/plugin_integrity.hpp>
#include <gtopt/sha256.hpp>
#include <gtopt/solver_cfg.hpp>

#if GTOPT_PLATFORM_POSIX
#  include <sys/stat.h>
#else
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

// ELF hosts (Linux): the file reader and the in-memory PT_NOTE scan.
// Mach-O (macOS) has neither header: read_elf_identity() reports that it
// is not available and find_loaded_object() uses dladdr (no build-id).
#if __has_include(<elf.h>) && __has_include(<link.h>)
#  include <elf.h>
#  include <link.h>
#  define GTOPT_PLUGIN_INTEGRITY_ELF 1
#else
#  define GTOPT_PLUGIN_INTEGRITY_ELF 0
#endif
#if __has_include(<dlfcn.h>)
#  include <dlfcn.h>
#  include <gtopt/platform/process.hpp>
#  define GTOPT_PLUGIN_INTEGRITY_DLADDR 1
#else
#  define GTOPT_PLUGIN_INTEGRITY_DLADDR 0
#endif

namespace gtopt
{

namespace
{

#if GTOPT_PLUGIN_INTEGRITY_ELF
/// Upper bounds on what we read from a file (defensive: a corrupt header
/// must not make us allocate gigabytes).
constexpr std::uint64_t k_max_note_bytes = std::uint64_t {1} << 20U;
constexpr std::uint64_t k_max_strtab_bytes = std::uint64_t {64} << 20U;
constexpr std::uint64_t k_max_dynamic_bytes = std::uint64_t {1} << 20U;

constexpr std::size_t align_up(std::size_t v, std::size_t a) noexcept
{
  return (v + a - 1) / a * a;
}

std::string integrity_to_hex(std::span<const unsigned char> bytes)
{
  static constexpr std::string_view digits = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (const auto b : bytes) {
    out.push_back(digits[(static_cast<unsigned>(b) >> 4U) & 0xFU]);
    out.push_back(digits[b & 0xFU]);
  }
  return out;
}

/// Scan a PT_NOTE payload for the GNU build-id note.
std::string find_gnu_build_id(std::span<const unsigned char> notes,
                              std::size_t align)
{
  // ELF notes are 4- or 8-byte aligned.  p_align comes from the file: a
  // huge value made align_up() wrap around to an earlier offset, an
  // endless loop on a crafted plugin (found by fuzz/fuzz_elf_identity).
  align = align == 8 ? 8 : 4;
  std::size_t off = 0;
  while (off + sizeof(Elf64_Nhdr) <= notes.size()) {
    Elf64_Nhdr nh {};
    std::memcpy(&nh, notes.subspan(off).data(), sizeof(nh));
    off += sizeof(nh);
    const std::size_t name_end = off + nh.n_namesz;
    const std::size_t desc_off = align_up(name_end, align);
    const std::size_t desc_end = desc_off + nh.n_descsz;
    if (name_end > notes.size() || desc_end > notes.size()) {
      break;
    }
    const auto name = notes.subspan(off, nh.n_namesz);
    if (nh.n_type == NT_GNU_BUILD_ID && nh.n_namesz == 4
        && std::memcmp(name.data(), "GNU", 4) == 0 && nh.n_descsz > 0)
    {
      return integrity_to_hex(notes.subspan(desc_off, nh.n_descsz));
    }
    off = align_up(desc_end, align);
  }
  return {};
}

bool read_at(std::ifstream& in,
             std::uint64_t offset,
             void* dst,
             std::size_t size)
{
  // An ELF offset past the streamoff range would turn negative.
  if (std::cmp_greater(offset, std::numeric_limits<std::streamoff>::max())
      || std::cmp_greater(size, std::numeric_limits<std::streamsize>::max()))
  {
    return false;
  }
  in.clear();
  in.seekg(static_cast<std::streamoff>(offset));
  // istream::read takes char*; dst is raw ELF struct storage.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  in.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(size));
  return in.good() || std::cmp_equal(in.gcount(), size);
}

std::vector<std::string> split_path_list(std::string_view list)
{
  std::vector<std::string> out;
  while (!list.empty()) {
    const auto pos = list.find(':');
    const auto item = list.substr(0, pos);
    if (!item.empty()) {
      out.emplace_back(item);
    }
    if (pos == std::string_view::npos) {
      break;
    }
    list.remove_prefix(pos + 1);
  }
  return out;
}
#endif  // GTOPT_PLUGIN_INTEGRITY_ELF

IntegrityDecision make(IntegrityVerdict v, std::string status, std::string msg)
{
  return IntegrityDecision {
      .verdict = v,
      .status = std::move(status),
      .message = std::move(msg),
  };
}

}  // namespace

// ── Mach-O inspection ──────────────────────────────────────────────────────

namespace
{

[[nodiscard]] std::uint32_t macho_u32(std::span<const std::byte> bytes,
                                      std::size_t offset)
{
  std::array<unsigned char, 4> b {};
  std::memcpy(b.data(), bytes.subspan(offset, b.size()).data(), b.size());
  return static_cast<std::uint32_t>(b[0])
      | (static_cast<std::uint32_t>(b[1]) << 8U)
      | (static_cast<std::uint32_t>(b[2]) << 16U)
      | (static_cast<std::uint32_t>(b[3]) << 24U);
}

constexpr std::uint32_t k_macho_magic_64 = 0xfeedfacfU;  // MH_MAGIC_64
constexpr std::size_t k_macho_header_64 = 32;  // sizeof(mach_header_64)
constexpr std::uint32_t k_macho_lc_id_dylib = 0xdU;  // LC_ID_DYLIB
constexpr std::uint32_t k_macho_lc_uuid = 0x1bU;  // LC_UUID

}  // namespace

std::expected<MachOIdentity, std::string> parse_macho_identity(
    std::span<const std::byte> image)
{
  if (image.size() < k_macho_header_64) {
    return std::unexpected(std::string("Mach-O image shorter than its header"));
  }
  if (macho_u32(image, 0) != k_macho_magic_64) {
    return std::unexpected(
        std::string("not a 64-bit little-endian Mach-O image"));
  }
  const std::uint32_t ncmds = macho_u32(image, 16);
  const std::uint32_t sizeofcmds = macho_u32(image, 20);
  if (sizeofcmds > image.size() - k_macho_header_64) {
    return std::unexpected(std::format(
        "Mach-O load commands ({} bytes) exceed the image", sizeofcmds));
  }
  const auto cmds = image.subspan(k_macho_header_64, sizeofcmds);
  MachOIdentity id;
  std::size_t off = 0;
  for (std::uint32_t i = 0; i < ncmds; ++i) {
    if (cmds.size() - off < 8) {
      return std::unexpected(
          std::format("Mach-O load command {} is truncated", i));
    }
    const std::uint32_t cmd = macho_u32(cmds, off);
    const std::uint32_t size = macho_u32(cmds, off + 4);
    if (size < 8 || size > cmds.size() - off) {
      return std::unexpected(
          std::format("Mach-O load command {} has a bad size {}", i, size));
    }
    const auto lc = cmds.subspan(off, size);
    if (cmd == k_macho_lc_uuid && size >= 24) {
      id.uuid.clear();
      for (const auto byte : lc.subspan(8, 16)) {
        id.uuid += std::format("{:02x}", std::to_integer<unsigned>(byte));
      }
    } else if (cmd == k_macho_lc_id_dylib && size >= 24) {
      const std::uint32_t name_off = macho_u32(lc, 8);
      if (name_off >= 24 && name_off < size) {
        // NUL-terminated inside the command (searched there, never past).
        const auto name = lc.subspan(name_off);
        const auto end = std::ranges::find(name, std::byte {0});
        id.install_name.reserve(
            static_cast<std::size_t>(std::ranges::distance(name.begin(), end)));
        for (const auto byte : std::ranges::subrange(name.begin(), end)) {
          id.install_name.push_back(
              static_cast<char>(std::to_integer<unsigned char>(byte)));
        }
      }
    }
    off += size;
  }
  return id;
}

namespace
{

[[nodiscard]] std::uint32_t macho_be32(std::span<const std::byte> bytes,
                                       std::size_t offset)
{
  std::array<unsigned char, 4> b {};
  std::memcpy(b.data(), bytes.subspan(offset, b.size()).data(), b.size());
  return (static_cast<std::uint32_t>(b[0]) << 24U)
      | (static_cast<std::uint32_t>(b[1]) << 16U)
      | (static_cast<std::uint32_t>(b[2]) << 8U)
      | static_cast<std::uint32_t>(b[3]);
}

constexpr std::uint32_t k_macho_fat_magic = 0xcafebabeU;  // FAT_MAGIC (BE)
constexpr std::size_t k_macho_fat_arch = 20;  // sizeof(fat_arch)
constexpr std::uint32_t k_macho_max_fat_arches = 32;
/// Load commands larger than this are not a sane image.
constexpr std::uint32_t k_macho_max_sizeofcmds = 16U << 20U;

/// Read @p size bytes at @p offset; empty on a short read.
[[nodiscard]] std::vector<std::byte> macho_read(std::ifstream& in,
                                                std::uint64_t offset,
                                                std::size_t size)
{
  std::vector<std::byte> out(size);
  in.clear();
  in.seekg(static_cast<std::streamoff>(offset));
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  in.read(reinterpret_cast<char*>(out.data()),
          static_cast<std::streamsize>(size));
  if (!in || std::cmp_not_equal(in.gcount(), size)) {
    out.clear();
  }
  return out;
}

}  // namespace

std::uint32_t macho_host_cputype() noexcept
{
#if defined(__aarch64__) || defined(__arm64__)
  return 0x0100000cU;  // CPU_TYPE_ARM64
#elifdef __x86_64__
  return 0x01000007U;  // CPU_TYPE_X86_64
#else
  return 0;
#endif
}

std::expected<MachOIdentity, std::string> read_macho_identity(
    const std::filesystem::path& path, std::uint32_t cputype)
{
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return std::unexpected(std::format("{}: cannot open", path.string()));
  }
  std::uint64_t base = 0;
  auto head = macho_read(in, 0, k_macho_header_64);
  if (head.empty()) {
    return std::unexpected(
        std::format("{}: shorter than a Mach-O header", path.string()));
  }
  if (macho_be32(head, 0) == k_macho_fat_magic) {
    // Universal file: the slice of @p cputype.
    const std::uint32_t n = macho_be32(head, 4);
    if (n == 0 || n > k_macho_max_fat_arches) {
      return std::unexpected(std::format(
          "{}: bad universal header ({} slices)", path.string(), n));
    }
    const auto arches = macho_read(in, 8, n * k_macho_fat_arch);
    if (arches.empty()) {
      return std::unexpected(
          std::format("{}: truncated universal header", path.string()));
    }
    bool found = false;
    for (std::uint32_t i = 0; i < n; ++i) {
      const auto arch =
          std::span(arches).subspan(i * k_macho_fat_arch, k_macho_fat_arch);
      if (macho_be32(arch, 0) == cputype) {
        base = macho_be32(arch, 8);
        found = true;
        break;
      }
    }
    if (!found) {
      return std::unexpected(
          std::format("{}: universal file without a slice for CPU type {:#x}",
                      path.string(),
                      cputype));
    }
    head = macho_read(in, base, k_macho_header_64);
    if (head.empty()) {
      return std::unexpected(
          std::format("{}: truncated universal slice", path.string()));
    }
  }
  if (macho_u32(head, 0) != k_macho_magic_64) {
    return std::unexpected(std::format(
        "{}: not a 64-bit little-endian Mach-O image", path.string()));
  }
  const std::uint32_t sizeofcmds = macho_u32(head, 20);
  if (sizeofcmds > k_macho_max_sizeofcmds) {
    return std::unexpected(
        std::format("{}: Mach-O load commands too large ({} bytes)",
                    path.string(),
                    sizeofcmds));
  }
  const auto image = macho_read(in, base, k_macho_header_64 + sizeofcmds);
  if (image.empty()) {
    return std::unexpected(
        std::format("{}: Mach-O load commands truncated", path.string()));
  }
  auto id = parse_macho_identity(image);
  if (!id) {
    return std::unexpected(std::format("{}: {}", path.string(), id.error()));
  }
  return id;
}

std::expected<std::string, std::string> read_file_build_id(
    const std::filesystem::path& path)
{
  auto elf = read_elf_identity(path);
  if (elf) {
    return std::move(elf->build_id);
  }
  if (const auto macho = read_macho_identity(path)) {
    return macho->uuid;
  }
  return std::unexpected(std::move(elf.error()));
}

// ── ELF inspection ─────────────────────────────────────────────────────────

#if GTOPT_PLUGIN_INTEGRITY_ELF
std::expected<ElfIdentity, std::string> read_elf_identity(
    const std::filesystem::path& path)
{
  if constexpr (std::endian::native != std::endian::little) {
    return std::unexpected("ELF inspection supports little-endian hosts only");
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return std::unexpected(std::format("cannot open {}", path.string()));
  }
  Elf64_Ehdr eh {};
  static constexpr std::array<unsigned char, SELFMAG> elf_magic {
      ELFMAG0,
      ELFMAG1,
      ELFMAG2,
      ELFMAG3,
  };
  if (!read_at(in, 0, &eh, sizeof(eh))
      || !std::ranges::equal(std::span(eh.e_ident).first<SELFMAG>(), elf_magic))
  {
    return std::unexpected(std::format("{} is not an ELF file", path.string()));
  }
  if (eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_ident[EI_DATA] != ELFDATA2LSB
      || eh.e_phentsize != sizeof(Elf64_Phdr))
  {
    return std::unexpected(
        std::format("{} is not a 64-bit little-endian ELF", path.string()));
  }

  std::vector<Elf64_Phdr> phdrs(eh.e_phnum);
  if (eh.e_phnum == 0
      || !read_at(
          in, eh.e_phoff, phdrs.data(), phdrs.size() * sizeof(Elf64_Phdr)))
  {
    return std::unexpected(
        std::format("{}: cannot read program headers", path.string()));
  }

  ElfIdentity id;

  // Build-id from the PT_NOTE segments.
  for (const auto& ph : phdrs) {
    if (ph.p_type != PT_NOTE || ph.p_filesz == 0
        || ph.p_filesz > k_max_note_bytes)
    {
      continue;
    }
    std::vector<unsigned char> buf(ph.p_filesz);
    if (!read_at(in, ph.p_offset, buf.data(), buf.size())) {
      continue;
    }
    id.build_id = find_gnu_build_id(buf, ph.p_align);
    if (!id.build_id.empty()) {
      break;
    }
  }

  // SONAME / RUNPATH from PT_DYNAMIC (string table located via PT_LOAD).
  const auto dyn_it = std::ranges::find_if(
      phdrs, [](const Elf64_Phdr& ph) { return ph.p_type == PT_DYNAMIC; });
  if (dyn_it == phdrs.end() || dyn_it->p_filesz > k_max_dynamic_bytes) {
    return id;
  }
  std::vector<Elf64_Dyn> dyn(dyn_it->p_filesz / sizeof(Elf64_Dyn));
  if (!read_at(
          in, dyn_it->p_offset, dyn.data(), dyn.size() * sizeof(Elf64_Dyn)))
  {
    return id;
  }
  std::uint64_t strtab_vaddr = 0;
  std::uint64_t strsz = 0;
  std::optional<std::uint64_t> soname_off;
  std::optional<std::uint64_t> runpath_off;
  std::optional<std::uint64_t> rpath_off;
  std::vector<std::uint64_t> needed_off;
  // Elf64_Dyn::d_un is a union by the ELF ABI: which member is valid
  // depends on d_tag, checked by the switch.
  // NOLINTBEGIN(cppcoreguidelines-pro-type-union-access)
  for (const auto& d : dyn) {
    if (d.d_tag == DT_NULL) {
      break;
    }
    switch (d.d_tag) {
      case DT_STRTAB:
        strtab_vaddr = d.d_un.d_ptr;
        break;
      case DT_STRSZ:
        strsz = d.d_un.d_val;
        break;
      case DT_SONAME:
        soname_off = d.d_un.d_val;
        break;
      case DT_RUNPATH:
        runpath_off = d.d_un.d_val;
        break;
      case DT_RPATH:
        rpath_off = d.d_un.d_val;
        break;
      case DT_NEEDED:
        needed_off.push_back(d.d_un.d_val);
        break;
      default:
        break;
    }
  }
  // NOLINTEND(cppcoreguidelines-pro-type-union-access)
  if (strsz == 0 || strsz > k_max_strtab_bytes) {
    return id;
  }
  const auto load_it = std::ranges::find_if(
      phdrs,
      [strtab_vaddr](const Elf64_Phdr& ph)
      {
        // Wrap-safe: `p_vaddr + p_filesz` may overflow on hostile input.
        return ph.p_type == PT_LOAD && strtab_vaddr >= ph.p_vaddr
            && strtab_vaddr - ph.p_vaddr < ph.p_filesz;
      });
  if (load_it == phdrs.end()) {
    return id;
  }
  const auto delta = strtab_vaddr - load_it->p_vaddr;
  if (delta > std::numeric_limits<std::uint64_t>::max() - load_it->p_offset) {
    return id;  // the file offset would wrap
  }
  std::string strtab(strsz, '\0');
  if (!read_at(in, load_it->p_offset + delta, strtab.data(), strtab.size())) {
    return id;
  }
  const auto str_at = [&strtab](std::uint64_t off) -> std::string
  {
    if (off >= strtab.size()) {
      return {};
    }
    // NUL-terminated string at `off`, bounded by the table itself.
    const auto tail = std::string_view {strtab}.substr(off);
    return std::string {tail.substr(0, tail.find('\0'))};
  };
  if (soname_off) {
    id.soname = str_at(*soname_off);
  }
  for (const auto off : needed_off) {
    if (auto name = str_at(off); !name.empty()) {
      id.needed.push_back(std::move(name));
    }
  }
  if (runpath_off) {
    id.runpath = split_path_list(str_at(*runpath_off));
  } else if (rpath_off) {
    id.runpath = split_path_list(str_at(*rpath_off));
    id.runpath_is_rpath = true;
  }
  return id;
}

namespace
{

struct FindCtx
{
  std::uintptr_t addr {};
  std::optional<LoadedObject> found;
  bool first {true};
};

int find_object_cb(dl_phdr_info* info, std::size_t /*size*/, void* data)
{
  auto* ctx = static_cast<FindCtx*>(data);
  const bool is_main = std::exchange(ctx->first, false);
  const std::span phdrs(info->dlpi_phdr, info->dlpi_phnum);
  const bool contains = std::ranges::any_of(
      phdrs,
      [ctx, info](const ElfW(Phdr) & ph)
      {
        if (ph.p_type != PT_LOAD) {
          return false;
        }
        const auto start = info->dlpi_addr + ph.p_vaddr;
        return ctx->addr >= start && ctx->addr < start + ph.p_memsz;
      });
  if (!contains) {
    return 0;
  }
  LoadedObject obj;
  obj.is_main_program = is_main;
  for (const auto& ph : phdrs) {
    if (ph.p_type != PT_NOTE || ph.p_memsz == 0) {
      continue;
    }
    // The loader hands us the segment as an address (load bias + vaddr).
    const auto* base =
        // NOLINTNEXTLINE(performance-no-int-to-ptr,cppcoreguidelines-pro-type-reinterpret-cast)
        reinterpret_cast<const unsigned char*>(info->dlpi_addr + ph.p_vaddr);
    obj.build_id = find_gnu_build_id(std::span(base, ph.p_memsz), ph.p_align);
    if (!obj.build_id.empty()) {
      break;
    }
  }
  const std::string_view name =
      (info->dlpi_name != nullptr) ? info->dlpi_name : "";
  const std::filesystem::path p = (is_main || name.empty())
      ? std::filesystem::path("/proc/self/exe")
      : std::filesystem::path(name);
  std::error_code ec;
  const auto canon = std::filesystem::canonical(p, ec);
  obj.path = ec ? p : canon;
  ctx->found = std::move(obj);
  return 1;
}

}  // namespace

std::optional<LoadedObject> find_loaded_object(const void* address)
{
  if (address == nullptr) {
    return std::nullopt;
  }
  FindCtx ctx;
  ctx.addr = std::bit_cast<std::uintptr_t>(address);
  ::dl_iterate_phdr(find_object_cb, &ctx);
  return std::move(ctx.found);
}
#else  // not an ELF host

std::expected<ElfIdentity, std::string> read_elf_identity(
    const std::filesystem::path& path)
{
#  if GTOPT_PLATFORM_WINDOWS
  // PE images carry no GNU build-id / soname / runpath: plugin identity
  // on Windows is the SHA-256 of the file (docs/design/windows-port.md,
  // section 3.4); callers treat this like a file without a build-id.
  return std::unexpected(
      std::format("{} is a Windows PE image (no ELF identity)", path.string()));
#  else
  return std::unexpected(std::format(
      "{}: ELF inspection is not available on this platform", path.string()));
#  endif
}

#  if GTOPT_PLATFORM_WINDOWS
std::optional<LoadedObject> find_loaded_object(const void* address)
{
  if (address == nullptr) {
    return std::nullopt;
  }
  // A function the plugin imports without __declspec(dllimport) is
  // addressed through the import thunk in the plugin itself
  // (`jmp qword ptr [rip + disp32]`, FF 25): follow it to the IAT slot,
  // which holds the address in the DLL that exports it.  Without this a
  // solver library in its own DLL reads as "linked into the plugin".
  {
    std::array<unsigned char, 6> code {};
    std::memcpy(code.data(), address, code.size());
    if (code[0] == 0xFF && code[1] == 0x25) {
      std::int32_t disp = 0;
      std::memcpy(&disp, code.data() + 2, sizeof(disp));
      const auto slot = std::bit_cast<std::uintptr_t>(address) + code.size()
          + static_cast<std::intptr_t>(disp);
      const void* target = nullptr;
      std::memcpy(&target, std::bit_cast<const void*>(slot), sizeof(target));
      if (target != nullptr) {
        address = target;
      }
    }
  }
  HMODULE module = nullptr;
  if (::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                               | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(address),
                           &module)
      == 0)
  {
    return std::nullopt;
  }
  std::wstring buf(32768, L'\0');
  const DWORD n =
      ::GetModuleFileNameW(module, buf.data(), static_cast<DWORD>(buf.size()));
  if (n == 0 || n >= buf.size()) {
    return std::nullopt;
  }
  buf.resize(n);
  LoadedObject obj;
  obj.is_main_program = module == ::GetModuleHandleW(nullptr);
  std::error_code ec;
  const std::filesystem::path p {buf};
  const auto canon = std::filesystem::canonical(p, ec);
  obj.path = ec ? p : canon;
  return obj;  // no build-id on PE: identity by SHA-256 of obj.path
}
#  else
std::optional<LoadedObject> find_loaded_object(const void* address)
{
#    if GTOPT_PLUGIN_INTEGRITY_DLADDR
  return find_loaded_object_dladdr(address);
#    else
  (void)address;
  return std::nullopt;
#    endif
}
#  endif

#endif  // GTOPT_PLUGIN_INTEGRITY_ELF

#if GTOPT_PLUGIN_INTEGRITY_DLADDR
std::optional<LoadedObject> find_loaded_object_dladdr(const void* address)
{
  if (address == nullptr) {
    return std::nullopt;
  }
  Dl_info info {};
  if (::dladdr(address, &info) == 0 || info.dli_fname == nullptr) {
    return std::nullopt;
  }
  std::error_code ec;
  const std::filesystem::path name {info.dli_fname};
  const auto canon = std::filesystem::canonical(name, ec);
  const auto exe = platform::executable_path();
  LoadedObject obj;
  obj.path = ec ? name : canon;
  // glibc reports the main program as argv[0]; dyld by its full path.
  obj.is_main_program = !exe.empty() && obj.path == exe;
  // Mach-O: dli_fbase is the image's mach_header_64 (what
  // _dyld_get_image_header returns for it), mapped with its load
  // commands; read LC_UUID / LC_ID_DYLIB there.  An ELF base starts with
  // 0x7f 'E' 'L' 'F' and is left alone (no build-id from this form).
  if (info.dli_fbase != nullptr) {
    const auto* base = static_cast<const std::byte*>(info.dli_fbase);
    std::array<std::byte, k_macho_header_64> header {};
    std::memcpy(header.data(), base, header.size());
    if (macho_u32(header, 0) == k_macho_magic_64) {
      const std::size_t total =
          k_macho_header_64 + std::size_t {macho_u32(header, 20)};
      if (const auto id = parse_macho_identity(std::span(base, total))) {
        obj.build_id = id->uuid;
        obj.soname = id->install_name;
      }
    }
  }
  return obj;
}
#endif

std::string short_build_id(std::string_view build_id)
{
  return std::string(build_id.substr(0, 12));
}

// ── Build-id manifest ──────────────────────────────────────────────────────

std::optional<std::string> parse_build_id_manifest(std::string_view text)
{
  const auto first = text.find_first_not_of(" \t\r\n");
  if (first == std::string_view::npos) {
    return std::nullopt;
  }
  text.remove_prefix(first);
  const auto end = text.find_first_of(" \t\r\n");
  const auto token = text.substr(0, end);
  // A GNU build-id is at least 8 bytes (16 hex digits) in practice; the
  // shortest the linkers emit is --build-id=fast/md5 (16 bytes).
  if (token.size() < 16 || token.size() % 2 != 0
      || !std::ranges::all_of(
          token, [](unsigned char c) { return std::isxdigit(c) != 0; }))
  {
    return std::nullopt;
  }
  std::string id(token);
  std::ranges::transform(
      id, id.begin(), [](unsigned char c) { return std::tolower(c); });
  return id;
}

std::optional<std::string> read_build_id_manifest(
    const std::filesystem::path& plugin_path)
{
  auto manifest = plugin_path;
  manifest += k_build_id_manifest_suffix;
  std::ifstream in(manifest);
  if (!in) {
    return std::nullopt;
  }
  std::string line;
  std::getline(in, line);
  return parse_build_id_manifest(line);
}

// ── Policy ─────────────────────────────────────────────────────────────────

std::optional<PluginCheckMode> parse_plugin_check_mode(std::string_view text)
{
  std::string s(text);
  std::ranges::transform(
      s, s.begin(), [](unsigned char c) { return std::tolower(c); });
  if (s == "warning" || s == "warn") {
    return PluginCheckMode::warning;
  }
  if (s == "error") {
    return PluginCheckMode::error;
  }
  return std::nullopt;
}

std::optional<PluginCheckMode> plugin_check_mode_from_env()
{
  const char* v = std::getenv(std::string(k_plugin_check_env).c_str());
  if (v == nullptr || *v == '\0') {
    return std::nullopt;
  }
  if (const auto mode = parse_plugin_check_mode(v)) {
    return mode;
  }
  SPDLOG_WARN("{}='{}' is not 'warning' or 'error'; using the default '{}'",
              k_plugin_check_env,
              v,
              to_string(k_default_plugin_check_mode));
  return std::nullopt;
}

PluginIntegrityPolicy PluginIntegrityPolicy::from_env()
{
  return {.mode = plugin_check_mode_from_env().value_or(
              k_default_plugin_check_mode)};
}

std::string describe_plugin_check(PluginCheckMode mode,
                                  PluginCheckSource source)
{
  if (source == PluginCheckSource::compiled_default) {
    return std::format(
        "plugin check: {} ({})", to_string(mode), to_string(source));
  }
  return std::format("plugin check: {} ({}; compiled default: {})",
                     to_string(mode),
                     to_string(source),
                     to_string(k_default_plugin_check_mode));
}

IntegrityDecision integrity_finding(std::string status,
                                    std::string message,
                                    const PluginIntegrityPolicy& policy)
{
  const bool refuse = policy.strict || policy.mode == PluginCheckMode::error;
  if (policy.strict) {
    message += std::format(
        " {}; forced by plugin trust 'strict', which has no override).",
        k_plugin_refused_marker);
  } else {
    message += refuse ? std::format(
                            " {}; use --plugin-check=warning or "
                            "GTOPT_PLUGIN_CHECK=warning to load it anyway).",
                            k_plugin_refused_marker)
                      : " Loading it anyway (use --plugin-check=error or "
                        "GTOPT_PLUGIN_CHECK=error to refuse it).";
  }
  return make(refuse ? IntegrityVerdict::refuse : IntegrityVerdict::warn,
              std::move(status),
              std::move(message));
}

IntegrityDecision check_plugin_build_id(
    std::string_view plugin,
    std::optional<std::string_view> manifest_id,
    std::optional<std::string_view> file_id,
    const PluginIntegrityPolicy& policy)
{
  if (!file_id || file_id->empty()) {
    return integrity_finding(
        "no build-id",
        std::format("Plugin {} has no ELF GNU build-id note; its identity "
                    "cannot be verified.",
                    plugin),
        policy);
  }
  if (!manifest_id) {
    return integrity_finding(
        "no manifest",
        std::format("Plugin {} has no build-id manifest ({}{}); its identity "
                    "cannot be verified.",
                    plugin,
                    plugin,
                    k_build_id_manifest_suffix),
        policy);
  }
  if (*manifest_id == *file_id) {
    return make(IntegrityVerdict::ok, "match", {});
  }
  return integrity_finding(
      "MISMATCH",
      std::format("Plugin {} build-id {} does not match its manifest ({}): "
                  "the .so was replaced or copied without its manifest; "
                  "reinstall or rebuild it.",
                  plugin,
                  short_build_id(*file_id),
                  short_build_id(*manifest_id)),
      policy);
}

IntegrityDecision check_plugin_build_tag(
    std::string_view plugin,
    std::string_view host_tag,
    std::optional<std::string_view> plugin_tag,
    const PluginIntegrityPolicy& policy)
{
  if (!plugin_tag) {
    return integrity_finding(
        "unknown",
        std::format("Plugin {} does not report a build tag (built by an "
                    "older gtopt); cannot tell which build it belongs to.",
                    plugin),
        policy);
  }
  if (*plugin_tag == host_tag) {
    return make(IntegrityVerdict::ok, "match", {});
  }
  return integrity_finding(
      "differs",
      std::format("Plugin {} comes from another gtopt build (plugin tag "
                  "'{}', this binary '{}'): another build tree or a stale "
                  "install; set GTOPT_PLUGIN_DIR to this build's plugins.",
                  plugin,
                  *plugin_tag,
                  host_tag),
      policy);
}

std::string SolverVersion::str() const
{
  if (!known()) {
    return "unknown";
  }
  if (patch < 0) {
    return std::format("{}.{}", major, minor);
  }
  return std::format("{}.{}.{}", major, minor, patch);
}

IntegrityDecision check_solver_version(std::string_view solver,
                                       const SolverVersion& compiled,
                                       const SolverVersion& runtime,
                                       bool statically_linked,
                                       std::string_view library_path,
                                       const PluginIntegrityPolicy& policy)
{
  const auto where =
      library_path.empty() ? std::string_view {"(unknown path)"} : library_path;
  if (!compiled.known() || !runtime.known()) {
    return make(
        IntegrityVerdict::ok, statically_linked ? "static" : "unchecked", {});
  }
  if (compiled.major != runtime.major || compiled.minor != runtime.minor) {
    return integrity_finding(
        "MISMATCH",
        std::format("Solver '{}': plugin was compiled against {} {} but the "
                    "loaded library {} is {}: a different solver library is "
                    "shadowing the one the plugin was built with (check "
                    "LD_LIBRARY_PATH / ~/.local/lib) or the plugin is stale.",
                    solver,
                    solver,
                    compiled.str(),
                    where,
                    runtime.str()),
        policy);
  }
  if (compiled.patch >= 0 && runtime.patch >= 0
      && compiled.patch != runtime.patch)
  {
    return make(IntegrityVerdict::ok,
                "patch differs",
                std::format("Solver '{}': compiled against {}, running {} "
                            "from {} (patch-level difference only).",
                            solver,
                            compiled.str(),
                            runtime.str(),
                            where));
  }
  return make(IntegrityVerdict::ok, "match", {});
}

std::string solver_allow_unpinned_env(std::string_view solver)
{
  std::string up(solver);
  std::ranges::transform(
      up, up.begin(), [](unsigned char c) { return std::toupper(c); });
  return std::format("GTOPT_{}_ALLOW_UNPINNED", up);
}

namespace
{

/// A failed pin / identity check: warn when an override applies (naming
/// it), else refuse with the ways to override it.
IntegrityDecision overridable_finding(std::string_view solver,
                                      std::string status,
                                      std::string message,
                                      const VersionPinOverrides& overrides,
                                      const PluginIntegrityPolicy& policy,
                                      bool identity = true)
{
  const auto env = solver_allow_unpinned_env(solver);
  if (policy.strict) {
    // Production mode: no override, not even an explicit one.
    message += std::format(
        " {}; forced by plugin trust 'strict', which ignores ${} and "
        "-D{}=ON).",
        k_plugin_refused_marker,
        env,
        env);
    return make(
        IntegrityVerdict::refuse, std::move(status), std::move(message));
  }
  std::string reason;
  if (overrides.env_allow_unpinned) {
    reason = std::format("${} is set", env);
  } else if (overrides.built_allow_unpinned) {
    reason = std::format("the plugin was built with -D{}=ON", env);
  } else if (policy.mode == PluginCheckMode::warning) {
    reason = "plugin check mode 'warning'";
  }
  if (!reason.empty()) {
    message += std::format(" Loading it anyway ({}).", reason);
    return make(IntegrityVerdict::warn, std::move(status), std::move(message));
  }
  // Only the pin honours the build flag; the identity check passes
  // overrides without it, and must not suggest it.
  message += std::format(
      " {}; set {}=1{} or use --plugin-check=warning to load it anyway).",
      k_plugin_refused_marker,
      env,
      identity ? std::string {} : std::format(", rebuild with -D{}=ON,", env));
  return make(IntegrityVerdict::refuse, std::move(status), std::move(message));
}

}  // namespace

bool solver_allow_unpinned_from_env(std::string_view solver)
{
  const auto name = solver_allow_unpinned_env(solver);
  return env_flag_on(std::getenv(name.c_str()), name);
}

IntegrityDecision check_solver_version_pin(std::string_view solver,
                                           const SolverVersion& pinned,
                                           const SolverVersion& runtime,
                                           std::string_view library_path,
                                           const VersionPinOverrides& overrides,
                                           const PluginIntegrityPolicy& policy)
{
  if (!pinned.known()) {
    return make(IntegrityVerdict::ok, {}, {});
  }
  const bool verifiable =
      runtime.known() && (pinned.patch < 0 || runtime.patch >= 0);
  if (verifiable && runtime.major == pinned.major
      && runtime.minor == pinned.minor
      && (pinned.patch < 0 || runtime.patch == pinned.patch))
  {
    return make(IntegrityVerdict::ok, "pinned", {});
  }

  const auto where =
      library_path.empty() ? std::string_view {"(unknown path)"} : library_path;
  std::string up(solver);
  std::ranges::transform(
      up, up.begin(), [](unsigned char c) { return std::toupper(c); });
  std::string message = verifiable
      ? std::format(
            "Solver '{}': the loaded library {} is {} {}, but this "
            "gtopt pins {} {} (the release CI builds and the goldens "
            "are generated with; another release can end on another "
            "optimal vertex of a degenerate LP and change duals and "
            "costs).",
            solver,
            where,
            solver,
            runtime.str(),
            solver,
            pinned.str())
      : std::format(
            "Solver '{}': the loaded library {} does not report its "
            "version, so the pin to {} {} cannot be verified.",
            solver,
            where,
            solver,
            pinned.str());
  message += std::format(
      " Fix: rebuild gtopt against a {} {} prefix (-D{}_ROOT_DIR=, e.g. "
      "~/opt/{}-{}) and do not shadow that library through LD_LIBRARY_PATH.",
      solver,
      pinned.str(),
      up,
      solver,
      pinned.str());
  return overridable_finding(solver,
                             verifiable ? "UNPINNED" : "pin unverified",
                             std::move(message),
                             overrides,
                             policy,
                             /*identity=*/false);
}

const LinkedLibraryRecord* match_linked_library(
    const std::vector<LinkedLibraryRecord>& records,
    const LoadedLibraryIdentity& loaded)
{
  if (!loaded.soname.empty()) {
    const auto it =
        std::ranges::find(records, loaded.soname, &LinkedLibraryRecord::soname);
    if (it != records.end()) {
      return &*it;
    }
  }
  const auto name = loaded.path.filename();
  if (name.empty()) {
    return nullptr;
  }
  const auto it = std::ranges::find_if(records,
                                       [&name](const LinkedLibraryRecord& r)
                                       { return r.path.filename() == name; });
  return it != records.end() ? &*it : nullptr;
}

std::string sha256_file(const std::filesystem::path& path)
{
  return sha256_file_hex(path).value_or(std::string {});
}

IntegrityDecision check_solver_library_identity(
    std::string_view solver,
    const std::vector<LinkedLibraryRecord>* records,
    const LoadedLibraryIdentity& loaded,
    bool statically_linked,
    const VersionPinOverrides& pin_overrides,
    const PluginIntegrityPolicy& policy)
{
  // A build that accepts an unpinned VERSION (-DGTOPT_<S>_ALLOW_UNPINNED=ON,
  // as install.sh builds) still has to run with the very library it
  // linked: only the env override and the warning mode relax identity.
  const VersionPinOverrides overrides {
      .env_allow_unpinned = pin_overrides.env_allow_unpinned,
  };
  if (statically_linked) {
    return make(IntegrityVerdict::ok, "static", {});
  }
  if (records == nullptr || loaded.path.empty()) {
    return make(IntegrityVerdict::ok, "unchecked", {});
  }
  // Windows: the linked-libraries table is generated from ELF dynamic
  // sections and stays empty for a PE plugin (its PE form is milestone
  // M2/M6, docs/design/windows-port.md), so there is nothing to compare.
  if (platform::is_windows && records->empty()) {
    return make(IntegrityVerdict::ok, "unchecked (no PE table)", {});
  }
  const auto describe_loaded = [&loaded]
  {
    return std::format(
        "{} (soname {}, {})",
        loaded.path.string(),
        loaded.soname.empty() ? std::string("none") : loaded.soname,
        loaded.build_id.empty() ? std::string("no build-id")
                                : "build-id " + loaded.build_id);
  };
  const auto env_hint = std::format(
      "LD_LIBRARY_PATH={}, LD_PRELOAD={}",
      loaded.ld_library_path.empty() ? "<unset>" : loaded.ld_library_path,
      loaded.ld_preload.empty() ? "<unset>" : loaded.ld_preload);

  const auto* expected = match_linked_library(*records, loaded);
  if (expected == nullptr) {
    std::string linked;
    for (const auto& r : *records) {
      linked += std::format(
          "{}{} ({})", linked.empty() ? "" : ", ", r.path.string(), r.soname);
    }
    return overridable_finding(
        solver,
        "FOREIGN",
        std::format(
            "Solver '{}': the solver code in use comes from {}, which is not "
            "a library the plugin was linked against ({}); a foreign library "
            "is interposing the solver ({}). Fix: remove it from "
            "LD_PRELOAD / LD_LIBRARY_PATH.",
            solver,
            describe_loaded(),
            linked.empty() ? std::string("none recorded") : linked,
            env_hint),
        overrides,
        policy);
  }

  const auto expected_id = !expected->build_id.empty()
      ? "build-id " + expected->build_id
      : "sha256 " + expected->sha256;
  std::string_view loaded_value;
  std::string_view expected_value;
  if (!expected->build_id.empty()) {
    loaded_value = loaded.build_id;
    expected_value = expected->build_id;
  } else if (!expected->sha256.empty()) {
    loaded_value = loaded.sha256;
    expected_value = expected->sha256;
  } else {
    return make(IntegrityVerdict::ok, "unchecked", {});
  }
  const bool full_hash =
      !expected->build_id.empty() && !expected->sha256.empty();
  if (!loaded_value.empty() && loaded_value == expected_value) {
    if (!full_hash) {
      return make(IntegrityVerdict::ok, "verified", {});
    }
    // Full-library hash (GTOPT_SOLVER_LIB_FULL_HASH): the build-id note can
    // be copied into a different file; the content hash cannot.
    if (loaded.sha256 == expected->sha256) {
      return make(IntegrityVerdict::ok, "verified, sha256 verified", {});
    }
    if (loaded.sha256.empty() && loaded.sha256_skipped) {
      return make(IntegrityVerdict::ok,
                  "verified (build-id; sha256 skipped: security checks light)",
                  {});
    }
    const bool unread = loaded.sha256.empty();
    return overridable_finding(
        solver,
        unread ? "sha256 unverified" : "SHA256 MISMATCH",
        std::format(
            "Solver '{}': the loaded library {} has the build-id of the "
            "library the plugin was built against ({}) but {} (expected "
            "sha256 {}): its content differs -- a modified or forged copy "
            "({}). Fix: restore {}, or rebuild gtopt against the library you "
            "want to use.",
            solver,
            describe_loaded(),
            expected->path.string(),
            unread ? std::string("its content cannot be read")
                   : "sha256 " + loaded.sha256,
            expected->sha256,
            env_hint,
            expected->path.string()),
        overrides,
        policy);
  }
  const bool unverified = loaded_value.empty();
  return overridable_finding(
      solver,
      unverified ? "unverified" : "FOREIGN",
      std::format(
          "Solver '{}': the loaded library {} is not the library the plugin "
          "was built against ({}, {}){}; a foreign or replaced solver library "
          "({}). Fix: remove it from LD_LIBRARY_PATH / LD_PRELOAD, restore "
          "{}, or rebuild gtopt against the library you want to use.",
          solver,
          describe_loaded(),
          expected->path.string(),
          expected_id,
          unverified ? ": its identity cannot be read" : "",
          env_hint,
          expected->path.string()),
      overrides,
      policy);
}

IntegrityDecision check_runpath_shadowing(
    std::string_view solver,
    const std::filesystem::path& loaded_library,
    const std::filesystem::path& runpath_library,
    std::string_view ld_library_path,
    const PluginIntegrityPolicy& policy)
{
  if (runpath_library.empty() || runpath_library == loaded_library) {
    return make(IntegrityVerdict::ok, "ok", {});
  }
  return integrity_finding(
      "shadowed",
      std::format("Solver '{}': loaded {} but the plugin's RUNPATH points to "
                  "{} (LD_LIBRARY_PATH={}).",
                  solver,
                  loaded_library.string(),
                  runpath_library.string(),
                  ld_library_path.empty() ? std::string_view {"<unset>"}
                                          : ld_library_path),
      policy);
}

std::filesystem::path resolve_in_runpath(
    std::string_view soname,
    const std::vector<std::string>& runpath,
    const std::filesystem::path& origin)
{
  if (soname.empty()) {
    return {};
  }
  for (auto dir : runpath) {
    for (const std::string_view token : {"${ORIGIN}", "$ORIGIN"}) {
      for (auto pos = dir.find(token); pos != std::string::npos;
           pos = dir.find(token))
      {
        dir.replace(pos, token.size(), origin.string());
      }
    }
    const auto candidate = std::filesystem::path(dir) / soname;
    std::error_code ec;
    if (std::filesystem::exists(candidate, ec)) {
      const auto canon = std::filesystem::canonical(candidate, ec);
      return ec ? candidate : canon;
    }
  }
  return {};
}

std::vector<std::filesystem::path> origin_dependencies(
    const std::vector<std::string>& needed,
    const std::vector<std::string>& runpath,
    const std::filesystem::path& origin)
{
  std::vector<std::filesystem::path> out;
  if (origin.empty()) {
    return out;
  }
  std::error_code ec;
  const auto origin_canon = std::filesystem::weakly_canonical(origin, ec);
  const auto& base = ec ? origin : origin_canon;
  const auto from_origin = [&](const std::string& dir)
  { return dir.contains("$ORIGIN") || dir.contains("${ORIGIN}"); };
  for (const auto& soname : needed) {
    // The first RUNPATH entry that provides it, as the loader searches.
    for (const auto& dir : runpath) {
      const auto hit = resolve_in_runpath(soname, {dir}, base);
      if (hit.empty()) {
        continue;
      }
      if (from_origin(dir)) {
        out.push_back(hit);
      }
      break;
    }
  }
  return out;
}

std::string describe_solver_library(const SolverLibraryReport& lib)
{
  if (!lib.reported) {
    return "solver library not reported (plugin predates build info)";
  }
  // A library without a runtime version query (libCbc, a static CPLEX)
  // reports none: say so, never "unknown" (internal #1120).
  std::string out =
      std::format("runtime {}, compiled {} ({})",
                  lib.runtime.known() ? lib.runtime.str() : "not reported",
                  lib.compiled.str(),
                  lib.version_check.status);
  if (lib.pinned.known()) {
    out += std::format(", pin {} ({})", lib.pinned.str(), lib.pin_check.status);
  }
  if (lib.statically_linked) {
    out += ", linked statically into the plugin";
  } else if (!lib.library_path.empty()) {
    out += std::format(", {}", lib.library_path.string());
  }
  if (!lib.statically_linked) {
    const auto& id = lib.identity_check.status;
    const bool show_id = !id.empty() && id != "unchecked";
    if (!lib.library_build_id.empty()) {
      out += std::format(" [build-id {}{}{}]",
                         short_build_id(lib.library_build_id),
                         show_id ? ", " : "",
                         show_id ? id : std::string {});
    } else if (show_id) {
      out += std::format(" [{}]", id);
    }
  }
  if (!lib.runpath_library.empty()) {
    out += std::format(" -- SHADOWS RUNPATH {}", lib.runpath_library.string());
  }
  return out;
}

std::string solver_library_summary(const SolverLibraryReport& lib)
{
  if (!lib.library_description.empty()) {
    return lib.library_description;
  }
  const auto& v = lib.runtime.known() ? lib.runtime : lib.compiled;
  std::string out = lib.solver;
  out += v.known() ? std::format(" {}", v.str()) : " (version not reported)";
  if (!lib.library_build_id.empty()) {
    out += std::format(" [build-id {}]", short_build_id(lib.library_build_id));
  }
  return out;
}

// ── Plugin trust ────────────────────────────────────────────────────────

std::optional<PluginTrustMode> parse_plugin_trust_mode(std::string_view text)
{
  std::string lower;
  lower.reserve(text.size());
  for (const char c : text) {
    lower.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (lower == "standard" || lower == "default" || lower == "permissive") {
    return PluginTrustMode::standard;
  }
  if (lower == "strict") {
    return PluginTrustMode::strict;
  }
  return std::nullopt;
}

std::string strict_trust_error(const std::vector<std::string>& failures)
{
  if (failures.empty()) {
    return {};
  }
  std::string out = std::format(
      "{} the solver plugins: {} plugin check{} failed.  Every check is "
      "fatal in strict mode (no fallback to another solver, no "
      "--plugin-check=warning, GTOPT_<SOLVER>_ALLOW_UNPINNED or "
      "GTOPT_SOLVER_FALLBACK_ON_REFUSED override):",
      k_strict_trust_error_marker,
      failures.size(),
      failures.size() == 1 ? "" : "s");
  for (const auto& f : failures) {
    out += std::format("\n  - {}", f);
  }
  out +=
      "\nFix the plugin installation (owner, permissions, allow-list, "
      "build) or run with --plugin-trust standard.";
  return out;
}

PluginTrustMode plugin_trust_mode_from_env()
{
  const auto* env = std::getenv(std::string {k_plugin_trust_env}.c_str());
  if (env == nullptr || *env == '\0') {
    return k_default_plugin_trust_mode;
  }
  if (const auto mode = parse_plugin_trust_mode(env)) {
    return *mode;
  }
  SPDLOG_WARN("${}='{}' is not 'standard' or 'strict'; using 'strict'",
              k_plugin_trust_env,
              env);
  return PluginTrustMode::strict;
}

std::filesystem::path pinned_plugin_directory(
    const std::filesystem::path& exe_dir)
{
  if (!k_plugin_pinned_dir.empty()) {
    return std::filesystem::path {k_plugin_pinned_dir};
  }
  if (exe_dir.empty()) {
    return {};
  }
  return (exe_dir / ".." / "lib" / "gtopt" / "plugins").lexically_normal();
}

std::string plugin_ownership_problem(const std::filesystem::path& path,
                                     unsigned euid)
{
#if GTOPT_PLATFORM_WINDOWS
  std::ignore = euid;
  const auto problem = [](const std::filesystem::path& p,
                          std::string_view what) -> std::string
  { return platform::windows_write_access_problem(p, what); };
#else
  const auto problem = [euid](const std::filesystem::path& p,
                              std::string_view what) -> std::string
  {
    struct stat st {};
    if (::stat(p.c_str(), &st) != 0) {
      return std::format("cannot stat its {} '{}'", what, p.string());
    }
    if (st.st_uid != 0 && st.st_uid != euid) {
      return std::format(
          "its {} '{}' is owned by uid {}, not by root or the user gtopt "
          "runs as (uid {})",
          what,
          p.string(),
          st.st_uid,
          euid);
    }
    if ((st.st_mode & (mode_t {S_IWGRP} | mode_t {S_IWOTH})) != 0) {
      return std::format("its {} '{}' is writable by {}",
                         what,
                         p.string(),
                         (st.st_mode & S_IWOTH) != 0 ? "others" : "its group");
    }
    return {};
  };
#endif
  if (auto why = problem(path, "file"); !why.empty()) {
    return why;
  }
  auto dir = path.parent_path();
  if (dir.empty()) {
    dir = ".";
  }
  return problem(dir, "directory");
}

std::expected<std::vector<PluginAllowEntry>, std::string>
parse_plugin_allowlist(std::string_view text)
{
  std::vector<PluginAllowEntry> out;
  std::size_t line_no = 0;
  constexpr std::string_view ws = " \t\r";
  constexpr std::size_t sha256_hex_len = 64;
  for (const auto part : text | std::views::split('\n')) {
    ++line_no;
    std::string_view line {part.begin(), part.end()};
    const auto b = line.find_first_not_of(ws);
    if (b == std::string_view::npos || line[b] == '#') {
      continue;
    }
    line.remove_prefix(b);
    const auto hash_end = line.find_first_of(ws);
    const auto hash = line.substr(0, hash_end);
    if (hash.size() != sha256_hex_len
        || !std::ranges::all_of(
            hash,
            [](char c)
            { return std::isxdigit(static_cast<unsigned char>(c)); }))
    {
      return std::unexpected(std::format(
          "plugin allow-list line {}: '{}' is not a SHA-256 hex digest",
          line_no,
          hash));
    }
    PluginAllowEntry e;
    for (const char c : hash) {
      e.sha256.push_back(
          static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (hash_end != std::string_view::npos) {
      auto name = line.substr(hash_end);
      const auto nb = name.find_first_not_of(ws);
      if (nb != std::string_view::npos) {
        name = name.substr(nb, name.find_last_not_of(ws) - nb + 1);
        if (name.starts_with('*')) {
          name.remove_prefix(1);
        }
        e.file_name = std::filesystem::path {name}.filename().string();
      }
    }
    out.push_back(std::move(e));
  }
  return out;
}

IntegrityDecision check_plugin_allowlist(
    const std::filesystem::path& plugin_path,
    std::string_view sha256,
    const std::vector<PluginAllowEntry>& allowlist)
{
  const auto file_name = plugin_path.filename().string();
  const bool listed = !sha256.empty()
      && std::ranges::any_of(
          allowlist,
          [&](const PluginAllowEntry& e)
          {
            return e.sha256 == sha256
                && (e.file_name.empty() || e.file_name == file_name);
          });
  if (listed) {
    return {.verdict = IntegrityVerdict::ok, .status = "allow-listed"};
  }
  return {
      .verdict = IntegrityVerdict::refuse,
      .status = "NOT ALLOW-LISTED",
      .message = std::format(
          "Refusing to load plugin {}: its SHA-256 {} is not in the plugin "
          "allow-list (${}); add `{}  {}` to the list if this plugin is "
          "trusted",
          plugin_path.string(),
          sha256.empty() ? std::string_view {"(unreadable)"} : sha256,
          k_plugin_allowlist_env,
          sha256,
          file_name),
  };
}

const std::expected<std::vector<PluginAllowEntry>, std::string>*
plugin_allowlist_from_env()
{
  using List = std::expected<std::vector<PluginAllowEntry>, std::string>;
  // NOLINTNEXTLINE(concurrency-mt-unsafe): read-only, no setenv here
  const auto* f = std::getenv(std::string {k_plugin_allowlist_env}.c_str());
  if (f == nullptr || *f == '\0') {
    return nullptr;
  }
  // One parse per distinct value (normally exactly one per process); the
  // entries live as long as the process, so the pointer stays valid.
  static std::mutex mutex;
  static std::map<std::string, List> cache;
  const std::scoped_lock lock(mutex);
  const std::string name {f};
  if (const auto it = cache.find(name); it != cache.end()) {
    return &it->second;
  }
  const auto read_list = [&name] -> List
  {
    // An allow-list is a small text file; the cap stops a pathological
    // ${GTOPT_PLUGIN_ALLOWLIST} target before the slurp.
    constexpr std::uintmax_t max_allowlist_bytes = std::uintmax_t {1024} * 1024;
    std::error_code ec;
    const auto size = std::filesystem::file_size(name, ec);
    if (!ec && size > max_allowlist_bytes) {
      return std::unexpected(std::format(
          "plugin allow-list ${}={} is {} bytes, over the {}-byte limit",
          k_plugin_allowlist_env,
          name,
          size,
          max_allowlist_bytes));
    }
    const std::ifstream in {name};
    if (!in) {
      return std::unexpected(
          std::format("cannot read the plugin allow-list ${}={}",
                      k_plugin_allowlist_env,
                      name));
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    auto parsed = parse_plugin_allowlist(buf.str());
    if (parsed) {
      SPDLOG_INFO("plugin allow-list {}: {} entr{}",
                  name,
                  parsed->size(),
                  parsed->size() == 1 ? "y" : "ies");
    }
    return parsed;
  };
  return &cache.emplace(name, read_list()).first->second;
}

namespace
{
std::atomic<PluginAdmissionHook>& admission_hook_slot() noexcept
{
  static std::atomic<PluginAdmissionHook> hook {nullptr};
  return hook;
}
}  // namespace

void set_plugin_admission_hook(PluginAdmissionHook hook) noexcept
{
  admission_hook_slot().store(hook, std::memory_order_release);
}

PluginAdmissionHook plugin_admission_hook() noexcept
{
  return admission_hook_slot().load(std::memory_order_acquire);
}

}  // namespace gtopt
