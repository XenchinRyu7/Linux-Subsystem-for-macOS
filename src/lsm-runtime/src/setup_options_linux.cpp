// Setup options backend: csr profile / boot-args parsing, storage root
// inspection and preparation, and temporary-CSR apply/restore state.
#include "lsm/setup_options.hpp"

#include "lsm/smbios.hpp"

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/statvfs.h>
#include <sys/vfs.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
namespace lsm::runtime {
namespace {

// ---- small JSON object reader ---------------------------------------------
// The setup body mixes these keys with fresh-install fields, so parse the
// top-level object properly and ignore unknown keys, but never guess at
// the type of a known one.

struct JsonValue {
  char kind = 0;  // s=string b=bool n=number o=object a=array u=null
  std::string str;
  bool boolean = false;
};

struct JsonReader {
  const std::string& s;
  size_t p = 0;
  explicit JsonReader(const std::string& body) : s(body) {}
  void ws() {
    while (p < s.size() && std::isspace(static_cast<unsigned char>(s[p]))) ++p;
  }
  bool take(char c) {
    ws();
    if (p < s.size() && s[p] == c) { ++p; return true; }
    return false;
  }
  bool literal(const char* word) {
    size_t n = std::strlen(word);
    if (s.compare(p, n, word) != 0) return false;
    p += n;
    return true;
  }
  static void utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
      out += static_cast<char>(cp);
    } else if (cp < 0x800) {
      out += static_cast<char>(0xC0 | (cp >> 6));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
      out += static_cast<char>(0xE0 | (cp >> 12));
      out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
      out += static_cast<char>(0xF0 | (cp >> 18));
      out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
      out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    }
  }
  bool hex4(uint32_t& cp) {
    if (p + 4 > s.size()) return false;
    cp = 0;
    for (int i = 0; i < 4; ++i) {
      char h = s[p++];
      cp <<= 4;
      if (h >= '0' && h <= '9') cp += static_cast<uint32_t>(h - '0');
      else if (h >= 'a' && h <= 'f') cp += static_cast<uint32_t>(h - 'a' + 10);
      else if (h >= 'A' && h <= 'F') cp += static_cast<uint32_t>(h - 'A' + 10);
      else return false;
    }
    return true;
  }
  bool string(std::string& out) {
    ws();
    if (p >= s.size() || s[p] != '"') return false;
    ++p;
    out.clear();
    for (; p < s.size(); ++p) {
      unsigned char c = static_cast<unsigned char>(s[p]);
      if (c == '"') { ++p; return true; }
      if (c < 0x20) return false;
      if (c != '\\') { out += static_cast<char>(c); continue; }
      if (++p >= s.size()) return false;
      switch (s[p]) {
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case '/': out += '/'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'u': {
          ++p;
          uint32_t cp = 0;
          if (!hex4(cp)) return false;
          --p;  // loop step moves past the last hex digit
          if (cp >= 0xD800 && cp <= 0xDBFF && p + 2 < s.size() &&
              s[p + 1] == '\\' && s[p + 2] == 'u') {
            size_t save = p;
            p += 3;
            uint32_t low = 0;
            if (hex4(low) && low >= 0xDC00 && low <= 0xDFFF) {
              cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
              --p;
            } else {
              p = save;
            }
          }
          utf8(out, cp);
          break;
        }
        default: return false;
      }
    }
    return false;
  }
  bool value(JsonValue& out, int depth = 0) {
    if (depth > 32) return false;
    ws();
    if (p >= s.size()) return false;
    char c = s[p];
    if (c == '"') {
      out.kind = 's';
      return string(out.str);
    }
    if (c == '{' || c == '[') {
      out.kind = c == '{' ? 'o' : 'a';
      char close = c == '{' ? '}' : ']';
      ++p;
      if (take(close)) return true;
      for (;;) {
        if (c == '{') {
          std::string key;
          if (!string(key) || !take(':')) return false;
        }
        JsonValue nested;
        if (!value(nested, depth + 1)) return false;
        if (take(',')) continue;
        return take(close);
      }
    }
    if (literal("true")) { out.kind = 'b'; out.boolean = true; return true; }
    if (literal("false")) { out.kind = 'b'; out.boolean = false; return true; }
    if (literal("null")) { out.kind = 'u'; return true; }
    size_t begin = p;
    while (p < s.size() &&
           (std::isdigit(static_cast<unsigned char>(s[p])) ||
            std::strchr("-+.eE", s[p])))
      ++p;
    if (p == begin) return false;
    out.kind = 'n';
    out.str = s.substr(begin, p - begin);
    return true;
  }
};

bool parse_json_object(const std::string& body,
                       std::map<std::string, JsonValue>& fields,
                       std::string& error) {
  JsonReader r(body);
  r.ws();
  if (r.p >= body.size()) return true;  // empty body == all defaults
  if (!r.take('{')) {
    error = "setup options must be a JSON object";
    return false;
  }
  if (!r.take('}')) {
    for (;;) {
      std::string key;
      if (!r.string(key) || !r.take(':')) {
        error = "malformed JSON in setup options";
        return false;
      }
      JsonValue v;
      if (!r.value(v)) {
        error = "malformed JSON value for '" + key + "'";
        return false;
      }
      if (!fields.emplace(key, v).second) {
        error = "duplicate key '" + key + "' in setup options";
        return false;
      }
      if (r.take(',')) continue;
      if (r.take('}')) break;
      error = "malformed JSON in setup options";
      return false;
    }
  }
  r.ws();
  if (r.p != body.size()) {
    error = "trailing data after setup options JSON";
    return false;
  }
  return true;
}

std::string json_escape(const std::string& s) {
  std::string out;
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out += static_cast<char>(c);
        }
    }
  }
  return out;
}
std::string json_str(const std::string& s) {
  return "\"" + json_escape(s) + "\"";
}
const char* json_bool(bool b) { return b ? "true" : "false"; }
std::string hex32(uint32_t v) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "0x%X", v);
  return buf;
}

struct CsrProfileInfo {
  const char* name;
  uint32_t value;
  const char* description;
  const char* danger;
};
const CsrProfileInfo kCsrProfiles[] = {
    {"sip", 0x0,
     "System Integrity Protection fully enabled (macOS default).",
     "none"},
    {"minimal", 0x2,
     "Only CSR_ALLOW_UNRESTRICTED_FS: unrestricted filesystem access, "
     "everything else stays protected.",
     "low"},
    {"oclp", 0xFFF,
     "All SIP protections disabled (OpenCore Legacy Patcher style). "
     "Required by some root patches, but removes macOS tamper "
     "protection entirely.",
     "high"},
    {"custom", 0,
     "A csr-active-config value you specify yourself. Make sure you "
     "know what each bit disables.",
     "high"},
};
const CsrProfileInfo* find_profile(const std::string& name) {
  for (auto& p : kCsrProfiles)
    if (name == p.name) return &p;
  return nullptr;
}

bool parse_custom_csr(const JsonValue& v, uint32_t& out, std::string& error) {
  if (v.kind == 'n') {
    // JSON integer only: no sign, fraction or exponent.
    uint64_t value = 0;
    if (v.str.empty()) goto invalid;
    for (char c : v.str) {
      if (!std::isdigit(static_cast<unsigned char>(c))) goto invalid;
      value = value * 10 + static_cast<uint64_t>(c - '0');
      if (value > 0xFFFFFFFFull) goto invalid;
    }
    out = static_cast<uint32_t>(value);
    return true;
  }
  if (v.kind == 's') {
    std::string s = v.str;
    size_t b = s.find_first_not_of(" \t");
    size_t e = s.find_last_not_of(" \t");
    if (b == std::string::npos) goto invalid;
    s = s.substr(b, e - b + 1);
    if (s.size() < 3 || s.size() > 10 || s[0] != '0' ||
        (s[1] != 'x' && s[1] != 'X'))
      goto invalid;
    uint32_t value = 0;
    for (size_t i = 2; i < s.size(); ++i) {
      char c = s[i];
      value <<= 4;
      if (c >= '0' && c <= '9') value |= static_cast<uint32_t>(c - '0');
      else if (c >= 'a' && c <= 'f') value |= static_cast<uint32_t>(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') value |= static_cast<uint32_t>(c - 'A' + 10);
      else goto invalid;
    }
    out = value;
    return true;
  }
invalid:
  error = "csr_custom must be a \"0x...\" hex string (1-8 digits) or an "
          "integer between 0 and 4294967295";
  return false;
}

bool valid_setup_boot_args(const std::string& args, std::string& error) {
  if (args.size() > 512) {
    error = "boot_args is too long (max 512 characters)";
    return false;
  }
  for (unsigned char c : args)
    if (c < 0x20 || c == 0x7F) {
      error = "boot_args must not contain control characters or newlines";
      return false;
    }
  return true;
}

// ---- storage helpers --------------------------------------------------------

bool expand_home(const std::string& path, std::string& out,
                 std::string& error) {
  if (path.empty()) {
    error = "storage path is empty";
    return false;
  }
  for (unsigned char c : path)
    if (c < 0x20 || c == 0x7F) {
      error = "storage path must not contain control characters";
      return false;
    }
  if (path == "~" || path.rfind("~/", 0) == 0) {
    const char* home = std::getenv("HOME");
    if (!home || !*home) {
      error = "cannot expand '~': HOME is not set";
      return false;
    }
    out = std::string(home) + path.substr(1);
    return true;
  }
  if (path[0] == '~') {
    error = "only '~' and '~/...' home expansion is supported";
    return false;
  }
  out = path;
  return true;
}

// Prove writability by creating and removing a real temporary file.
bool probe_writable(const fs::path& dir, std::string& why) {
  std::string tmpl = (dir / ".lsm-write-test-XXXXXX").string();
  std::vector<char> buf(tmpl.begin(), tmpl.end());
  buf.push_back('\0');
  int fd = ::mkstemp(buf.data());
  if (fd < 0) {
    why = std::strerror(errno);
    return false;
  }
  bool ok = ::write(fd, "lsm", 3) == 3;
  if (!ok) why = std::strerror(errno);
  ::close(fd);
  ::unlink(buf.data());
  return ok;
}

bool has_vm_under(const fs::path& root) {
  std::error_code ec;
  fs::path vms = root / "runtime" / "reims-ctl" / "vms";
  for (auto& entry : fs::directory_iterator(vms, ec)) {
    if (!entry.is_directory(ec)) continue;
    if (fs::exists(entry.path() / "disk.qcow2", ec) ||
        fs::exists(entry.path() / "opencore.qcow2", ec))
      return true;
  }
  return fs::exists(root / "disk.qcow2", ec);
}

bool has_lsm_data(const fs::path& root) {
  std::error_code ec;
  const fs::path markers[] = {
      root / "runtime" / "reims-ctl" / "vms",
      root / "runtime" / "reims-ctl" / "qemu",
      root / "runtime" / "reims-ctl" / "prebuilt",
      root / "runtime" / "reims-ctl" / "installers",
      root / "runtime" / "config",
      root / "cache" / "cargo" / "bin" / "reims-ctl",
  };
  for (auto& marker : markers)
    if (fs::exists(marker, ec)) return true;
  return has_vm_under(root);
}

fs::path temporary_csr_state_path(const std::string& root) {
  std::string expanded, ignored;
  if (!expand_home(root, expanded, ignored)) expanded = root;
  return fs::path(expanded) / "runtime" / "config" / "temporary-csr.conf";
}

bool safe_state_name(const std::string& name) {
  if (name.empty() || name.size() > 63) return false;
  for (unsigned char c : name)
    if (!std::isalnum(c) && c != '.' && c != '-' && c != '_') return false;
  return name != "." && name != "..";
}

fs::path sip_state_path(const std::string& root, const std::string& vm_name) {
  std::string expanded, ignored;
  if (!expand_home(root, expanded, ignored)) expanded = root;
  return fs::path(expanded) / "runtime" / "config" / "sip" /
         (vm_name + ".conf");
}

bool same_path(const std::string& a, const std::string& b) {
  if (a == b) return true;
  std::error_code ec;
  return fs::weakly_canonical(fs::path(a), ec) ==
         fs::weakly_canonical(fs::path(b), ec);
}

}  // namespace

bool parse_csr_options_json(const std::string& body, CsrOptions& out,
                            std::string& error) {
  std::map<std::string, JsonValue> fields;
  if (!parse_json_object(body, fields, error)) return false;
  CsrOptions options;
  auto field = [&fields](const char* key) -> const JsonValue* {
    auto it = fields.find(key);
    return it == fields.end() ? nullptr : &it->second;
  };
  if (const JsonValue* v = field("csr_profile")) {
    if (v->kind != 's' || !find_profile(v->str)) {
      error = "csr_profile must be one of: sip, minimal, oclp, custom";
      return false;
    }
    options.profile = v->str;
  }
  bool have_custom = false;
  uint32_t custom_value = 0;
  if (const JsonValue* v = field("csr_custom")) {
    // An empty string is how an untouched custom field arrives; it only
    // counts as a value when the custom profile actually needs one.
    if (!(v->kind == 's' && v->str.empty())) {
      if (!parse_custom_csr(*v, custom_value, error)) return false;
      have_custom = true;
    }
  }
  if (options.profile == "custom") {
    if (!have_custom) {
      error = "csr_profile \"custom\" requires csr_custom";
      return false;
    }
    options.value = custom_value;
  } else {
    options.value = find_profile(options.profile)->value;
  }
  if (const JsonValue* v = field("csr_temporary")) {
    if (v->kind != 'b') {
      error = "csr_temporary must be a boolean";
      return false;
    }
    options.temporary = v->boolean;
  }
  if (const JsonValue* v = field("boot_args")) {
    if (v->kind != 's') {
      error = "boot_args must be a string";
      return false;
    }
    options.boot_args = v->str;
  }
  if (!valid_setup_boot_args(options.boot_args, error)) return false;
  if (const JsonValue* v = field("boot_args_set")) {
    if (v->kind != 'b') {
      error = "boot_args_set must be a boolean";
      return false;
    }
    options.boot_args_set = v->boolean;
  }
  if (const JsonValue* v = field("boot_args_confirmed")) {
    if (v->kind != 'b') {
      error = "boot_args_confirmed must be a boolean";
      return false;
    }
    options.boot_args_confirmed = v->boolean;
  }
  // Confirmation is enforced when applying, where the current value is
  // known: re-applying the boot-args already in OpenCore is not a change
  // and must not demand confirmation.
  out = options;
  error.clear();
  return true;
}

std::string csr_options_json(const CsrOptions& options) {
  const CsrProfileInfo* profile = find_profile(options.profile);
  std::string out = "{\"csr_profile\":" + json_str(options.profile) +
                    ",\"csr_value\":" + std::to_string(options.value) +
                    ",\"csr_value_hex\":" + json_str(hex32(options.value)) +
                    ",\"csr_temporary\":" + json_bool(options.temporary) +
                    ",\"boot_args\":" + json_str(options.boot_args) +
                    ",\"boot_args_set\":" + json_bool(options.boot_args_set) +
                    ",\"boot_args_confirmed\":" +
                    json_bool(options.boot_args_confirmed) +
                    ",\"description\":" +
                    json_str(profile ? profile->description : "") +
                    ",\"danger\":" +
                    json_str(profile ? profile->danger : "high") +
                    ",\"profiles\":[";
  bool first = true;
  for (auto& p : kCsrProfiles) {
    if (!first) out += ",";
    first = false;
    uint32_t value = std::string(p.name) == "custom" &&
                             options.profile == "custom"
                         ? options.value
                         : p.value;
    out += "{\"profile\":" + json_str(p.name) +
           ",\"value\":" + std::to_string(value) +
           ",\"value_hex\":" + json_str(hex32(value)) +
           ",\"description\":" + json_str(p.description) +
           ",\"danger\":" + json_str(p.danger) + "}";
  }
  return out + "]}";
}

namespace {
// Filesystem type name from statfs magic; tmpfs/ramfs are RAM-backed and
// must be warned about as VM storage (small, volatile, reboot-wiped).
void fill_filesystem_info(const fs::path& probe, StorageInfo& out) {
  struct statfs sfs {};
  if (::statfs(probe.c_str(), &sfs) != 0) return;
  switch (static_cast<unsigned long>(sfs.f_type)) {
    case 0x01021994UL: out.filesystem_type = "tmpfs"; break;
    case 0x858458f6UL: out.filesystem_type = "ramfs"; break;
    case 0xEF53UL: out.filesystem_type = "ext2/3/4"; break;
    case 0x9123683EUL: out.filesystem_type = "btrfs"; break;
    case 0x58465342UL: out.filesystem_type = "xfs"; break;
    case 0x2fc12fc1UL: out.filesystem_type = "zfs"; break;
    case 0xF2F52010UL: out.filesystem_type = "f2fs"; break;
    case 0x794c7630UL: out.filesystem_type = "overlayfs"; break;
    default: {
      char buf[32];
      std::snprintf(buf, sizeof buf, "0x%lx",
                    static_cast<unsigned long>(sfs.f_type));
      out.filesystem_type = buf;
    }
  }
  out.is_tmpfs = out.filesystem_type == "tmpfs" ||
                 out.filesystem_type == "ramfs";
  if (out.is_tmpfs)
    out.warning =
        "This storage location is on " + out.filesystem_type +
        " (RAM-backed, e.g. /tmp): it is usually far too small for a "
        "macOS VM and its contents vanish on reboot. Choose a folder on "
        "a real disk instead.";
}
}  // namespace

bool inspect_storage_path(const std::string& path, StorageInfo& out,
                          std::string& error) {
  out = StorageInfo{};
  std::string expanded;
  if (!expand_home(path, expanded, error)) {
    out.error = error;
    return false;
  }
  fs::path candidate = fs::path(expanded).lexically_normal();
  if (!candidate.is_absolute()) {
    error = "storage path must be absolute: " + path;
    out.error = error;
    return false;
  }
  out.path = candidate.string();
  std::error_code ec;
  auto status = fs::status(candidate, ec);
  out.exists = fs::exists(status);
  if (!out.exists && fs::is_symlink(fs::symlink_status(candidate, ec))) {
    error = "storage path is a broken symlink: " + out.path;
    out.exists = true;
    out.error = error;
    return false;
  }
  if (out.exists && !fs::is_directory(status)) {
    error = "storage path exists and is not a directory: " + out.path;
    out.error = error;
    return false;
  }
  // For a path that does not exist yet, inspect the nearest existing
  // ancestor: that is where creation would have to succeed.
  fs::path probe = candidate;
  while (!fs::is_directory(probe, ec)) {
    if (!probe.has_parent_path() || probe.parent_path() == probe) {
      error = "no existing parent directory for storage path: " + out.path;
      out.error = error;
      return false;
    }
    probe = probe.parent_path();
  }
  std::string why;
  out.writable = probe_writable(probe, why);
  if (!out.writable)
    out.error = "storage path is not writable (" + probe.string() +
                "): " + why;
  struct statvfs vfs {};
  if (::statvfs(probe.c_str(), &vfs) == 0) {
    auto bytes = [](uint64_t blocks, uint64_t size) {
      __int128 total = static_cast<__int128>(blocks) * size;
      return total > UINT64_MAX ? UINT64_MAX
                                 : static_cast<uint64_t>(total);
    };
    out.free_bytes = bytes(vfs.f_bavail, vfs.f_frsize);
    out.total_bytes = bytes(vfs.f_blocks, vfs.f_frsize);
  } else if (out.error.empty()) {
    out.error = std::string("could not stat filesystem: ") +
                std::strerror(errno);
  }
  fill_filesystem_info(probe, out);
  out.has_vm = has_vm_under(candidate) ||
               has_vm_under(candidate / "LSM-Runtime");
  out.has_existing_data = has_lsm_data(candidate) ||
                          has_lsm_data(candidate / "LSM-Runtime");
  error.clear();
  return true;
}

bool carry_reims_runtime_assets(const std::string& source_root,
                                const std::string& dest_root,
                                std::string& error) {
  error.clear();
  if (source_root.empty() || dest_root.empty()) return true;
  std::string source_expanded, dest_expanded, ignored;
  if (!expand_home(source_root, source_expanded, ignored) ||
      !expand_home(dest_root, dest_expanded, ignored))
    return true;
  if (same_path(source_expanded, dest_expanded)) return true;
  fs::path source = fs::path(source_expanded).lexically_normal();
  fs::path dest = fs::path(dest_expanded).lexically_normal();
  std::error_code ec;
  if (!fs::is_directory(source, ec)) return true;
  const fs::path assets[] = {
      fs::path("runtime/reims-ctl/qemu"),
      fs::path("runtime/reims-ctl/prebuilt"),
      fs::path("runtime/reims-ctl/installers"),
      fs::path("runtime/reims-ctl/ambrosia"),
      fs::path("runtime/reims-ctl/install.toml"),
      fs::path("runtime/reims-ctl/bin/reims-ctl"),
      fs::path("cache/cargo/bin/reims-ctl"),
      fs::path("cache/cargo/bin/reims-util"),
      fs::path("cache/cargo/bin/reims-restore"),
      fs::path("bin/reims-ctl"),
  };
  for (auto& rel : assets) {
    fs::path from = source / rel;
    fs::path to = dest / rel;
    if (!fs::exists(fs::symlink_status(from, ec))) continue;
    if (fs::exists(fs::symlink_status(to, ec))) {
      // A dangling link is a broken import, not user data: replace it.
      if (fs::is_symlink(to, ec) && !fs::exists(to, ec)) fs::remove(to, ec);
      else continue;
    }
    // Link to the canonical target so a source asset that is itself a
    // symlink does not become a dangling link if the source root moves.
    fs::path target = fs::weakly_canonical(fs::absolute(from, ec), ec);
    if (ec) target = from;
    fs::create_directories(to.parent_path(), ec);
    if (fs::is_directory(target, ec))
      fs::create_directory_symlink(target, to, ec);
    else
      fs::create_symlink(target, to, ec);
    if (ec) {
      error = "could not link " + from.string() +
              " into the destination LSM root: " + ec.message();
      return false;
    }
  }
  return true;
}

namespace {
bool executable_file(const fs::path& p) {
  std::error_code ec;
  return fs::is_regular_file(p, ec) && ::access(p.c_str(), X_OK) == 0;
}
fs::path expanded_path(const std::string& path) {
  std::string expanded, ignored;
  if (!expand_home(path, expanded, ignored)) expanded = path;
  return fs::path(expanded).lexically_normal();
}
void add_candidate(std::vector<fs::path>& out, std::set<std::string>& seen,
                   const fs::path& p) {
  if (p.empty()) return;
  std::error_code ec;
  fs::path n = fs::weakly_canonical(p, ec);
  if (seen.insert(n.string()).second) out.push_back(n);
}
void add_child_candidates(std::vector<fs::path>& out,
                          std::set<std::string>& seen, const fs::path& base) {
  std::error_code ec;
  for (auto& e : fs::directory_iterator(base, ec))
    if (e.is_directory(ec)) add_candidate(out, seen, e.path());
}
bool link_missing_child(const fs::path& from, const fs::path& to,
                        std::string& error) {
  std::error_code ec;
  if (!fs::exists(from, ec)) return true;
  if (fs::exists(fs::symlink_status(to, ec))) {
    if (fs::is_symlink(to, ec) && !fs::exists(to, ec)) fs::remove(to, ec);
    else return true;
  }
  fs::create_directories(to.parent_path(), ec);
  fs::path target = fs::weakly_canonical(fs::absolute(from, ec), ec);
  if (ec) target = from;
  if (fs::is_directory(target, ec))
    fs::create_directory_symlink(target, to, ec);
  else
    fs::create_symlink(target, to, ec);
  if (ec) {
    error = "could not link " + from.string() + " to " + to.string() +
            ": " + ec.message();
    return false;
  }
  return true;
}
bool complete_incomplete_assets(const fs::path& source, const fs::path& dest,
                                std::string& error) {
  // Destination qemu/prebuilt/ambrosia may exist as empty or partial
  // directories from a broken import; fill only the missing children.
  const fs::path children[] = {
      fs::path("runtime/reims-ctl/qemu/current"),
      fs::path("runtime/reims-ctl/ambrosia/ambrosia-0.1.3.bin"),
  };
  for (auto& rel : children)
    if (!link_missing_child(source / rel, dest / rel, error)) return false;
  std::error_code ec;
  fs::path prebuilt = source / "runtime/reims-ctl/prebuilt";
  for (auto& e : fs::directory_iterator(prebuilt, ec)) {
    if (!link_missing_child(
            e.path(), dest / "runtime/reims-ctl/prebuilt" / e.path().filename(),
            error))
      return false;
  }
  return true;
}
fs::path exe_dir_path() {
  char buf[4096]{};
  ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n <= 0) return fs::current_path();
  return fs::path(std::string(buf, static_cast<size_t>(n))).parent_path();
}
int run_install_reims(const fs::path& script, const fs::path& dest,
                      const std::function<void(const std::string&)>& progress,
                      std::string& output_tail) {
  int pipefd[2];
  if (::pipe(pipefd) != 0) return 127;
  pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    return 127;
  }
  if (pid == 0) {
    ::setenv("LSM_ROOT", dest.c_str(), 1);
    ::dup2(pipefd[1], STDOUT_FILENO);
    ::dup2(pipefd[1], STDERR_FILENO);
    int dn = ::open("/dev/null", O_RDONLY);
    if (dn >= 0) ::dup2(dn, STDIN_FILENO);
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    ::execl("/bin/sh", "sh", script.c_str(), static_cast<char*>(nullptr));
    ::_exit(127);
  }
  ::close(pipefd[1]);
  std::string pending;
  char buf[4096];
  ssize_t n;
  while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0) {
    pending.append(buf, static_cast<size_t>(n));
    output_tail.append(buf, static_cast<size_t>(n));
    if (output_tail.size() > 8192)
      output_tail.erase(0, output_tail.size() - 8192);
    size_t pos;
    while ((pos = pending.find('\n')) != std::string::npos) {
      std::string line = pending.substr(0, pos);
      pending.erase(0, pos + 1);
      if (progress && !line.empty()) progress(line);
    }
  }
  ::close(pipefd[0]);
  int st = 0;
  ::waitpid(pid, &st, 0);
  return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}
std::string join_missing(const std::vector<std::string>& missing) {
  std::string out;
  for (size_t i = 0; i < missing.size(); ++i) {
    if (i) out += ", ";
    out += missing[i];
  }
  return out;
}
}  // namespace

namespace {
// reims-ctl finds VMs through a registry in its config dir
// ($XDG_CONFIG_HOME/reims-ctl/vms.toml, [[vm]] name/dir entries), not by
// scanning the vms folder. An imported VM folder alone is therefore
// invisible ("no VM named ...") until it is registered. LSM keeps the
// registry inside its root (xdg-config/) and registers every VM folder
// that holds a vm.toml, preserving existing entries.
bool register_reims_vms(const fs::path& dest) {
  std::error_code ec;
  fs::path vms = dest / "runtime/reims-ctl/vms";
  if (!fs::is_directory(vms, ec)) return true;
  fs::path registry = dest / "xdg-config/reims-ctl/vms.toml";
  std::string existing;
  {
    std::ifstream f(registry);
    existing.assign(std::istreambuf_iterator<char>(f),
                    std::istreambuf_iterator<char>());
  }
  auto esc = [](const std::string& s) {
    std::string o;
    for (char c : s) {
      if (c == '"' || c == '\\') o += '\\';
      o += c;
    }
    return o;
  };
  std::map<std::string, std::string> discovered;
  for (auto& e : fs::directory_iterator(vms, ec)) {
    if (!e.is_directory(ec) ||
        !fs::is_regular_file(e.path() / "vm.toml", ec))
      continue;
    // An empty installer = "" makes reims-ctl attach the VM folder as
    // an installer disk and QEMU exits; the key must be absent.
    {
      fs::path toml_path = e.path() / "vm.toml";
      std::ifstream in(toml_path);
      std::string text((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
      std::string fixed;
      std::istringstream lines(text);
      std::string line;
      bool changed = false;
      while (std::getline(lines, line)) {
        std::string t = line;
        size_t a = t.find_first_not_of(" \t");
        if (a != std::string::npos) t = t.substr(a);
        if (t.rfind("installer", 0) == 0 &&
            (t.find("= \"\"") != std::string::npos ||
             t.find("=\"\"") != std::string::npos)) {
          changed = true;
          continue;
        }
        fixed += line + "\n";
      }
      if (changed) {
        std::ofstream out(toml_path, std::ios::trunc);
        out << fixed;
      }
    }
    std::string name = e.path().filename().string();
    fs::path dir = fs::weakly_canonical(fs::absolute(e.path(), ec), ec);
    discovered[name] = dir.string();
  }

  // Drop stale [[vm]] entries: a same-name entry pointing elsewhere (the
  // VM was moved/re-imported) makes reims-ctl report "no VM named ..."
  // or open the wrong folder, and entries for vanished folders under
  // this root are dead weight. Entries for other roots are preserved.
  auto quoted_value = [](const std::string& block, const std::string& key) {
    std::istringstream lines(block);
    std::string line;
    while (std::getline(lines, line)) {
      size_t a = line.find_first_not_of(" \t");
      if (a == std::string::npos) continue;
      std::string t = line.substr(a);
      if (t.rfind(key, 0) != 0) continue;
      size_t q1 = t.find('"');
      size_t q2 = q1 == std::string::npos ? q1 : t.find('"', q1 + 1);
      if (q1 != std::string::npos && q2 != std::string::npos)
        return t.substr(q1 + 1, q2 - q1 - 1);
    }
    return std::string();
  };
  std::string kept;
  std::set<std::string> registered;
  {
    std::istringstream lines(existing);
    std::string line, block;
    bool in_vm = false;
    auto flush = [&]() {
      if (block.empty()) return;
      if (!in_vm) {
        kept += block;
        block.clear();
        return;
      }
      std::string name = quoted_value(block, "name");
      std::string dir = quoted_value(block, "dir");
      auto found = discovered.find(name);
      bool stale = false;
      if (found != discovered.end() && dir != found->second) stale = true;
      std::string vms_prefix =
          fs::weakly_canonical(fs::absolute(vms, ec), ec).string() + "/";
      if (dir.rfind(vms_prefix, 0) == 0 &&
          (found == discovered.end() || dir != found->second))
        stale = true;
      if (!stale) {
        kept += block;
        if (found != discovered.end() && dir == found->second)
          registered.insert(name);
      }
      block.clear();
    };
    while (std::getline(lines, line)) {
      std::string t = line;
      size_t a = t.find_first_not_of(" \t");
      if (a != std::string::npos) t = t.substr(a);
      if (t == "[[vm]]") {
        flush();
        in_vm = true;
      } else if (!t.empty() && t.front() == '[') {
        flush();
        in_vm = false;
      }
      block += line + "\n";
    }
    flush();
  }
  std::string additions;
  for (auto& [name, dir] : discovered) {
    if (registered.count(name)) continue;
    additions += "[[vm]]\nname = \"" + esc(name) + "\"\ndir = \"" +
                 esc(dir) + "\"\n";
  }
  if (additions.empty() && kept == existing) return true;
  fs::create_directories(registry.parent_path(), ec);
  std::ofstream f(registry, std::ios::trunc);
  f << kept;
  if (!kept.empty() && kept.back() != '\n') f << "\n";
  f << additions;
  return static_cast<bool>(f);
}
}  // namespace

std::vector<std::string> missing_reims_runtime_assets(
    const std::string& root) {
  fs::path r = expanded_path(root);
  std::vector<std::string> missing;
  if (!executable_file(r / "cache/cargo/bin/reims-ctl") &&
      !executable_file(r / "runtime/reims-ctl/bin/reims-ctl") &&
      !executable_file(r / "bin/reims-ctl"))
    missing.push_back("LSM runtime control");
  if (!executable_file(
          r / "runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64"))
    missing.push_back("QEMU");
  // Note: reims-ctl embeds ReimsGraphics.rom in its binary and writes
  // runtime/reims-ctl/prebuilt/ lazily on first `reims-ctl create`/`start`.
  // Requiring it here deadlocks clean installs before the first VM is created.
  std::error_code ec;
  if (!fs::is_directory(r / "runtime/reims-ctl/ambrosia", ec))
    missing.push_back("ambrosia firmware");
  if (!fs::is_regular_file(r / "runtime/reims-ctl/install.toml", ec))
    missing.push_back("runtime install record");
  return missing;
}

namespace {
int run_capture_simple(const std::vector<std::string>& argv,
                       const std::string& ld_library_path,
                       std::string& output) {
  int pipefd[2];
  if (::pipe(pipefd) != 0) return 127;
  pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    return 127;
  }
  if (pid == 0) {
    if (!ld_library_path.empty()) {
      std::string value = ld_library_path;
      if (const char* old = std::getenv("LD_LIBRARY_PATH"); old && *old)
        value += ":" + std::string(old);
      ::setenv("LD_LIBRARY_PATH", value.c_str(), 1);
    }
    ::dup2(pipefd[1], STDOUT_FILENO);
    ::dup2(pipefd[1], STDERR_FILENO);
    int dn = ::open("/dev/null", O_RDONLY);
    if (dn >= 0) ::dup2(dn, STDIN_FILENO);
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    std::vector<char*> a;
    for (auto& s : argv) a.push_back(const_cast<char*>(s.c_str()));
    a.push_back(nullptr);
    ::execvp(a[0], a.data());
    ::_exit(127);
  }
  ::close(pipefd[1]);
  char buf[4096];
  ssize_t n;
  output.clear();
  while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0)
    output.append(buf, static_cast<size_t>(n));
  ::close(pipefd[0]);
  int st = 0;
  ::waitpid(pid, &st, 0);
  return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

// QEMU may need host shared libraries (libspice-server, libslirp,
// libcacard on Arch) that are not installed system-wide. Supply them
// user-locally under <root>/deps instead of failing VM start.
bool ensure_qemu_shared_libs(
    const fs::path& dest,
    const std::function<void(const std::string&)>& progress,
    std::string& error) {
  fs::path qemu =
      dest / "runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64";
  std::error_code ec;
  if (!fs::is_regular_file(qemu, ec)) return true;
  fs::path deps_lib = dest / "deps/usr/lib";
  std::string out;
  if (run_capture_simple({qemu.string(), "--version"}, deps_lib.string(),
                         out) == 0)
    return true;
  if (out.find("shared libraries") == std::string::npos) return true;
  auto report = [&progress](const std::string& line) {
    if (progress) progress(line);
  };
  report("Fetching QEMU host libraries missing on this machine: " + out);
  fs::path deps = dest / "deps";
  fs::create_directories(deps, ec);
  for (const char* pkg : {"spice", "libslirp", "libcacard"}) {
    fs::path archive = deps / (std::string(pkg) + ".pkg.tar.zst");
    std::string url = "https://archlinux.org/packages/extra/x86_64/" +
                      std::string(pkg) + "/download/";
    std::string dl_out;
    int rc = run_capture_simple(
        {"curl", "-fsSL", "-o", archive.string(), url}, "", dl_out);
    if (rc != 0) {
      error = "QEMU cannot start (" + out +
              ") and downloading the Arch package '" + pkg +
              "' failed: " + dl_out +
              " Install spice, libslirp and libcacard with your package "
              "manager, then try again.";
      return false;
    }
    rc = run_capture_simple({"tar", "-xf", archive.string(), "-C",
                             deps.string()},
                            "", dl_out);
    if (rc != 0) {
      error = "QEMU cannot start (" + out + ") and extracting '" + pkg +
              "' into " + deps.string() + " failed: " + dl_out;
      return false;
    }
    fs::remove(archive, ec);
  }
  out.clear();
  if (run_capture_simple({qemu.string(), "--version"}, deps_lib.string(),
                         out) != 0) {
    error = "QEMU still cannot start after supplying host libraries: " +
            out +
            " Install the missing libraries with your package manager, "
            "then try again.";
    return false;
  }
  report("Supplied QEMU host libraries in " + deps.string());
  return true;
}
}  // namespace

bool ensure_reims_runtime_assets(
    const std::string& dest_root, const std::string& preferred_source,
    const std::function<void(const std::string&)>& progress,
    RuntimeAssetsStatus& status, std::string& error) {
  status = {};
  error.clear();
  fs::path dest = expanded_path(dest_root);
  status.missing = missing_reims_runtime_assets(dest.string());
  register_reims_vms(dest);
  if (status.missing.empty() &&
      !ensure_qemu_shared_libs(dest, progress, error)) {
    status.detail = error;
    return false;
  }
  if (status.missing.empty()) {
    status.ready = true;
    status.detail = "LSM runtime assets are ready in " + dest.string();
    return true;
  }
  auto report = [&progress](const std::string& line) {
    if (progress) progress(line);
  };
  report("Repairing missing LSM runtime components: " +
         join_missing(status.missing));

  std::vector<fs::path> candidates;
  std::set<std::string> seen;
  if (!preferred_source.empty())
    add_candidate(candidates, seen, expanded_path(preferred_source));
  if (const char* env = std::getenv("LSM_RUNTIME_SOURCE_ROOT");
      env && *env)
    add_candidate(candidates, seen, expanded_path(env));
  if (const char* home = std::getenv("HOME"); home && *home) {
    fs::path h(home);
    add_candidate(candidates, seen, h / ".local/share/lsm");
    add_candidate(candidates, seen, h / ".local/share/wsm");
    add_child_candidates(candidates, seen, h);
    add_child_candidates(candidates, seen, h / "LSM");
    add_child_candidates(candidates, seen, h / ".local/share");
  }
  for (auto& source : candidates) {
    if (same_path(source.string(), dest.string())) continue;
    if (missing_reims_runtime_assets(source.string()).size() >=
        status.missing.size())
      continue;
    report("Carrying LSM runtime assets from " + source.string());
    std::string carry_error;
    if (!carry_reims_runtime_assets(source.string(), dest.string(),
                                    carry_error) ||
        !complete_incomplete_assets(source, dest, carry_error)) {
      report("Could not carry runtime assets from " + source.string() +
             ": " + carry_error);
      continue;
    }
    status.missing = missing_reims_runtime_assets(dest.string());
    if (status.missing.empty()) {
      register_reims_vms(dest);
      if (!ensure_qemu_shared_libs(dest, progress, error)) {
        status.detail = error;
        return false;
      }
      status.ready = true;
      status.source_root = source.string();
      status.detail = "Repaired LSM runtime components from " +
                      source.string();
      report(status.detail);
      return true;
    }
  }

  // Last resort: fetch/build the runtime into this root.
  // install-reims.sh is the pre-rename name; existing installs may
  // still carry only that copy, so it stays as a fallback.
  std::vector<fs::path> scripts;
  for (const char* name : {"install-lsm-runtime.sh", "install-reims.sh"}) {
    scripts.push_back(exe_dir_path() / "../share/lsm" / name);
    scripts.push_back(dest / "share/lsm" / name);
    if (const char* home = std::getenv("HOME"); home && *home) {
      scripts.push_back(fs::path(home) / ".local/share/lsm" / name);
      scripts.push_back(fs::path(home) /
                        ".local/share/lsm-src/packaging/linux" / name);
    }
    scripts.push_back(fs::current_path() / "packaging/linux" / name);
  }
  for (auto& script : scripts) {
    std::error_code ec;
    fs::path normalized = fs::weakly_canonical(script, ec);
    if (!fs::is_regular_file(normalized, ec)) continue;
    report("Fetching/building missing LSM runtime components with " +
           normalized.string() + " (this can take a while)");
    std::string tail;
    int rc = run_install_reims(normalized, dest, progress, tail);
    status.missing = missing_reims_runtime_assets(dest.string());
    if (rc == 0 && status.missing.empty()) {
      register_reims_vms(dest);
      if (!ensure_qemu_shared_libs(dest, progress, error)) {
        status.detail = error;
        return false;
      }
      status.ready = true;
      status.detail = "Fetched/built LSM runtime components into " +
                      dest.string();
      report(status.detail);
      return true;
    }
    error = "Could not repair missing LSM runtime components (" +
            join_missing(status.missing) + ") in " + dest.string() +
            ": install-lsm-runtime.sh exited with code " + std::to_string(rc) +
            (tail.empty() ? std::string()
                          : ". Last output: " + tail) +
            " Check network/build tools, then try again.";
    status.detail = error;
    return false;
  }
  error = "Missing LSM runtime components (" +
          join_missing(status.missing) + ") in " + dest.string() +
          ", and no other LSM root or install-lsm-runtime.sh was found to "
          "repair them from. Re-run the LSM one-line installer, then "
          "try again.";
  status.detail = error;
  return false;
}

bool prepare_storage_root(const std::string& selected,
                          const std::string& current_root,
                          std::string& new_root, StorageInfo& info,
                          std::string& error) {
  StorageInfo selected_info;
  if (!inspect_storage_path(selected, selected_info, error)) {
    info = selected_info;
    return false;
  }
  fs::path base(selected_info.path);
  std::error_code ec;
  fs::path root;
  if (fs::is_directory(base / "runtime", ec) ||
      base.filename() == "LSM-Runtime") {
    root = base;  // already an LSM root (or named as one)
  } else if (fs::is_directory(base / "LSM-Runtime" / "runtime", ec)) {
    root = base / "LSM-Runtime";  // reuse the root prepared earlier
  } else {
    root = base / "LSM-Runtime";
  }
  new_root = root.string();

  const fs::path dirs[] = {
      root / "runtime" / "reims-ctl" / "vms",
      root / "cache" / "cargo" / "bin",
      root / "runtime" / "config",
      root / "logs",
      root / "fs",
  };
  for (auto& dir : dirs) {
    fs::create_directories(dir, ec);
    if (!fs::is_directory(dir, ec)) {
      error = "could not create storage directory " + dir.string() +
              (ec ? ": " + ec.message() : " (a file is in the way)");
      inspect_storage_path(new_root, info, error);
      return false;
    }
  }

  // Carry the reims runtime assets over from the current root by
  // symlink, so moving storage does not force a re-download/rebuild.
  // Anything already present in the new root wins.
  if (!carry_reims_runtime_assets(current_root, new_root, error)) {
    std::string inspect_error;
    inspect_storage_path(new_root, info, inspect_error);
    return false;
  }
  if (!inspect_storage_path(new_root, info, error)) return false;
  if (!info.writable) {
    error = info.error.empty() ? "prepared storage root is not writable"
                                : info.error;
    return false;
  }
  error.clear();
  return true;
}

std::string storage_info_json(const StorageInfo& info) {
  return "{\"path\":" + json_str(info.path) +
         ",\"exists\":" + json_bool(info.exists) +
         ",\"writable\":" + json_bool(info.writable) +
         ",\"has_existing_data\":" + json_bool(info.has_existing_data) +
         ",\"has_vm\":" + json_bool(info.has_vm) +
         ",\"free_bytes\":" + std::to_string(info.free_bytes) +
         ",\"total_bytes\":" + std::to_string(info.total_bytes) +
         ",\"filesystem_type\":" + json_str(info.filesystem_type) +
         ",\"is_tmpfs\":" + json_bool(info.is_tmpfs) +
         ",\"warning\":" + json_str(info.warning) +
         ",\"error\":" + json_str(info.error) + "}";
}

bool save_temporary_csr_state(const std::string& root,
                              const TemporaryCsrState& state,
                              std::string& error) {
  if (!safe_state_name(state.vm_name)) {
    error = "invalid VM name for SIP state: " + state.vm_name;
    return false;
  }
  for (const std::string* field :
       {&state.vm_name, &state.opencore_qcow2, &state.original_boot_args,
        &state.applied_boot_args, &state.backup_path,
        &state.pending_profile, &state.pending_boot_args}) {
    for (unsigned char c : *field)
      if (c < 0x20 || c == 0x7F) {
        error = "temporary CSR state must not contain control characters";
        return false;
      }
  }
  fs::path path = sip_state_path(root, state.vm_name);
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  if (!fs::is_directory(path.parent_path(), ec)) {
    error = "could not create " + path.parent_path().string();
    return false;
  }
  std::ostringstream body;
  body << "vm_name=" << state.vm_name << "\n"
       << "opencore_qcow2=" << state.opencore_qcow2 << "\n"
       << "original_csr=" << state.original_csr << "\n"
       << "original_present=" << (state.original_present ? 1 : 0) << "\n"
       << "applied_csr=" << state.applied_csr << "\n"
       << "original_boot_args=" << state.original_boot_args << "\n"
       << "applied_boot_args=" << state.applied_boot_args << "\n"
       << "temporary=" << (state.temporary ? 1 : 0) << "\n"
       << "boot_seen=" << (state.boot_seen ? 1 : 0) << "\n"
       << "backup_path=" << state.backup_path << "\n"
       << "pending_apply=" << (state.pending_apply ? 1 : 0) << "\n"
       << "pending_profile=" << state.pending_profile << "\n"
       << "pending_csr=" << state.pending_csr << "\n"
       << "pending_boot_args=" << state.pending_boot_args << "\n"
       << "pending_boot_args_set=" << (state.pending_boot_args_set ? 1 : 0)
       << "\n"
       << "pending_temporary=" << (state.pending_temporary ? 1 : 0) << "\n"
       << "pending_restore=" << (state.pending_restore ? 1 : 0) << "\n";
  fs::path tmp = path.string() + ".tmp";
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) {
      error = "could not write " + tmp.string();
      return false;
    }
    f << body.str();
    f.close();
    if (!f) {
      error = "could not write " + tmp.string();
      return false;
    }
  }
  ::chmod(tmp.c_str(), 0600);
  fs::rename(tmp, path, ec);
  if (!ec) {
    // Migration: the per-VM file supersedes a legacy single state file
    // naming the same VM.
    TemporaryCsrState legacy;
    fs::path legacy_path = temporary_csr_state_path(root);
    std::ifstream lf(legacy_path, std::ios::binary);
    std::string lline;
    while (std::getline(lf, lline))
      if (lline.rfind("vm_name=", 0) == 0 &&
          lline.substr(8) == state.vm_name) {
        std::error_code lec;
        fs::remove(legacy_path, lec);
        break;
      }
  }
  if (ec) {
    std::error_code ec2;
    fs::remove(tmp, ec2);
    error = "could not save temporary CSR state: " + ec.message();
    return false;
  }
  error.clear();
  return true;
}

namespace {
bool load_csr_state_file(const fs::path& path, TemporaryCsrState& state) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  TemporaryCsrState loaded;
  std::string line;
  auto parse_u32 = [](const std::string& v, uint32_t& out) {
    if (v.empty()) return false;
    uint64_t value = 0;
    for (char c : v) {
      if (!std::isdigit(static_cast<unsigned char>(c))) return false;
      value = value * 10 + static_cast<uint64_t>(c - '0');
      if (value > 0xFFFFFFFFull) return false;
    }
    out = static_cast<uint32_t>(value);
    return true;
  };
  while (std::getline(f, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string key = line.substr(0, eq);
    std::string value = line.substr(eq + 1);
    if (key == "vm_name") loaded.vm_name = value;
    else if (key == "opencore_qcow2") loaded.opencore_qcow2 = value;
    else if (key == "original_csr") {
      if (!parse_u32(value, loaded.original_csr)) return false;
    } else if (key == "original_present") loaded.original_present = value == "1";
    else if (key == "applied_csr") {
      if (!parse_u32(value, loaded.applied_csr)) return false;
    } else if (key == "original_boot_args") loaded.original_boot_args = value;
    else if (key == "applied_boot_args") loaded.applied_boot_args = value;
    else if (key == "temporary") loaded.temporary = value == "1";
    else if (key == "boot_seen") loaded.boot_seen = value == "1";
    else if (key == "backup_path") loaded.backup_path = value;
    else if (key == "pending_apply") loaded.pending_apply = value == "1";
    else if (key == "pending_profile") loaded.pending_profile = value;
    else if (key == "pending_csr") {
      if (!parse_u32(value, loaded.pending_csr)) return false;
    } else if (key == "pending_boot_args") loaded.pending_boot_args = value;
    else if (key == "pending_boot_args_set")
      loaded.pending_boot_args_set = value == "1";
    else if (key == "pending_temporary")
      loaded.pending_temporary = value == "1";
    else if (key == "pending_restore") loaded.pending_restore = value == "1";
  }
  if (loaded.opencore_qcow2.empty()) return false;
  state = loaded;
  return true;
}
}  // namespace

bool load_temporary_csr_state(const std::string& root,
                              TemporaryCsrState& state) {
  if (load_csr_state_file(temporary_csr_state_path(root), state))
    return true;
  // Per-VM state (post-install SIP settings): root-level callers from the
  // install/import flow still find the recorded state.
  std::error_code ec;
  fs::path dir = fs::path(root) / "runtime" / "config" / "sip";
  for (const auto& entry : fs::directory_iterator(dir, ec)) {
    if (entry.path().extension() == ".conf" &&
        load_csr_state_file(entry.path(), state))
      return true;
  }
  return false;
}

bool load_temporary_csr_state(const std::string& root,
                              const std::string& vm_name,
                              TemporaryCsrState& state) {
  if (!safe_state_name(vm_name)) return false;
  if (load_csr_state_file(sip_state_path(root, vm_name), state))
    return state.vm_name == vm_name;
  TemporaryCsrState legacy;
  if (load_csr_state_file(temporary_csr_state_path(root), legacy) &&
      legacy.vm_name == vm_name) {
    state = legacy;
    return true;
  }
  return false;
}

void clear_temporary_csr_state(const std::string& root) {
  std::error_code ec;
  fs::remove(temporary_csr_state_path(root), ec);
}

void clear_temporary_csr_state(const std::string& root,
                               const std::string& vm_name) {
  if (!safe_state_name(vm_name)) return;
  std::error_code ec;
  fs::remove(sip_state_path(root, vm_name), ec);
  TemporaryCsrState legacy;
  if (load_csr_state_file(temporary_csr_state_path(root), legacy) &&
      legacy.vm_name == vm_name)
    fs::remove(temporary_csr_state_path(root), ec);
}

namespace {
// Whole-image backup beside opencore.qcow2, taken before any SIP edit
// so the pre-change image can always be recovered manually.
bool backup_opencore_image(const std::string& opencore_qcow2,
                           std::string& backup_path, std::string& error) {
  std::string base = opencore_qcow2 + ".bak-sip-" +
                     std::to_string(static_cast<long long>(std::time(nullptr)));
  backup_path = base;
  for (int i = 1; fs::exists(backup_path); ++i)
    backup_path = base + "-" + std::to_string(i);
  std::error_code ec;
  fs::copy_file(opencore_qcow2, backup_path, fs::copy_options::none, ec);
  if (ec) {
    error = "could not back up " + opencore_qcow2 + ": " + ec.message();
    return false;
  }
  return true;
}

bool read_current_csr(const std::string& opencore_qcow2, uint32_t& csr,
                      bool& present, std::string& boot_args,
                      std::string& error) {
  if (!opencore_read_csr_qcow2(opencore_qcow2, csr, present, error))
    return false;
  bool boot_present = false;
  return opencore_read_boot_args_qcow2(opencore_qcow2, boot_args,
                                       boot_present, error);
}

// Fill next.original_* from an existing temporary state for the same
// image (resume / changing the applied value mid-temporary), else from
// the values currently in the image.
void seed_originals(const std::string& root, const std::string& vm_name,
                    const std::string& opencore_qcow2, uint32_t current_csr,
                    bool current_present,
                    const std::string& current_boot_args,
                    TemporaryCsrState& next) {
  TemporaryCsrState existing;
  if (load_temporary_csr_state(root, vm_name, existing) &&
      same_path(existing.opencore_qcow2, opencore_qcow2) &&
      (existing.temporary || existing.pending_apply ||
       existing.pending_restore)) {
    next.original_csr = existing.original_csr;
    next.original_present = existing.original_present;
    next.original_boot_args = existing.original_boot_args;
    next.boot_seen = existing.boot_seen;
    next.backup_path = existing.backup_path;
  } else {
    next.original_csr = current_csr;
    next.original_present = current_present;
    next.original_boot_args = current_boot_args;
  }
}
}  // namespace

namespace {
std::string boot_args_display(const std::string& value) {
  return value.empty() ? "(empty)" : "\"" + value + "\"";
}
bool boot_args_change_confirmed(const CsrOptions& options,
                                const std::string& current,
                                const std::string& target,
                                std::string& error) {
  if (current == target || options.boot_args_confirmed) return true;
  error = "Boot arguments would change from " + boot_args_display(current) +
          " to " + boot_args_display(target) +
          ". Tick the boot-arguments confirmation box to apply this change, "
          "or restore the current value.";
  return false;
}
}  // namespace

bool apply_temporary_csr(const std::string& root, const std::string& vm_name,
                         const std::string& opencore_qcow2,
                         const CsrOptions& options, TemporaryCsrState& state,
                         std::string& error) {
  if (!valid_setup_boot_args(options.boot_args, error)) return false;
  uint32_t current_csr = 0;
  bool current_present = false;
  std::string current_boot_args;
  if (!read_current_csr(opencore_qcow2, current_csr, current_present,
                        current_boot_args, error))
    return false;
  const bool set_boot_args = options.boot_args_set || !options.boot_args.empty();
  const std::string target_boot_args =
      set_boot_args ? options.boot_args : current_boot_args;
  if (!boot_args_change_confirmed(options, current_boot_args,
                                  target_boot_args, error))
    return false;

  TemporaryCsrState next;
  next.vm_name = vm_name;
  next.opencore_qcow2 = opencore_qcow2;
  next.applied_csr = options.value;
  next.applied_boot_args = target_boot_args;
  next.temporary = options.temporary;
  seed_originals(root, vm_name, opencore_qcow2, current_csr, current_present,
                 current_boot_args, next);
  {  // A queued change applied at stop has not booted yet.
    TemporaryCsrState existing;
    if (load_temporary_csr_state(root, vm_name, existing) &&
        existing.pending_apply)
      next.boot_seen = false;
  }
  const bool csr_changes = !current_present || current_csr != options.value;
  const bool boot_changes = current_boot_args != target_boot_args;
  // Back up the whole image before touching it; persist state first so
  // restore works even if applying fails halfway.
  if (csr_changes || boot_changes) {
    if (!backup_opencore_image(opencore_qcow2, next.backup_path, error))
      return false;
  }
  if (!save_temporary_csr_state(root, next, error)) return false;
  state = next;

  std::string backup;
  if (csr_changes) {
    if (!opencore_set_csr_qcow2(opencore_qcow2, options.value, backup,
                                error))
      return false;
  }
  if (boot_changes) {
    if (!opencore_set_boot_args_qcow2(opencore_qcow2, target_boot_args,
                                      backup, error))
      return false;
  }
  // Read back: the values in the image must now match the request.
  uint32_t back_csr = 0;
  bool back_present = false;
  std::string back_boot_args;
  if (!read_current_csr(opencore_qcow2, back_csr, back_present,
                        back_boot_args, error))
    return false;
  if (!back_present || back_csr != options.value ||
      back_boot_args != target_boot_args) {
    error = "SIP change did not verify on read-back; backup kept at " +
            next.backup_path;
    return false;
  }
  error.clear();
  return true;
}

bool queue_temporary_csr(const std::string& root, const std::string& vm_name,
                         const std::string& opencore_qcow2,
                         const CsrOptions& options, TemporaryCsrState& state,
                         std::string& error) {
  if (!valid_setup_boot_args(options.boot_args, error)) return false;
  uint32_t current_csr = 0;
  bool current_present = false;
  std::string current_boot_args;
  if (!read_current_csr(opencore_qcow2, current_csr, current_present,
                        current_boot_args, error))
    return false;
  const bool set_boot_args = options.boot_args_set || !options.boot_args.empty();
  const std::string target_boot_args =
      set_boot_args ? options.boot_args : current_boot_args;
  if (!boot_args_change_confirmed(options, current_boot_args,
                                  target_boot_args, error))
    return false;
  TemporaryCsrState next;
  next.vm_name = vm_name;
  next.opencore_qcow2 = opencore_qcow2;
  // Until the queued change is applied, the applied values are whatever
  // the image currently holds (or the earlier temporary values).
  next.applied_csr = current_csr;
  next.applied_boot_args = current_boot_args;
  next.temporary = options.temporary;
  seed_originals(root, vm_name, opencore_qcow2, current_csr, current_present,
                 current_boot_args, next);
  next.pending_apply = true;
  next.pending_restore = false;
  next.pending_profile = options.profile;
  next.pending_csr = options.value;
  next.pending_boot_args = options.boot_args;
  next.pending_boot_args_set = options.boot_args_set;
  next.pending_temporary = options.temporary;
  if (!save_temporary_csr_state(root, next, error)) return false;
  state = next;
  error.clear();
  return true;
}

bool queue_csr_restore(const std::string& root, const std::string& vm_name,
                       const std::string& opencore_qcow2,
                       TemporaryCsrState& state, std::string& error) {
  TemporaryCsrState existing;
  if (!load_temporary_csr_state(root, vm_name, existing) ||
      !same_path(existing.opencore_qcow2, opencore_qcow2)) {
    // No recorded originals: restoring means SIP fully on, boot-args
    // left as they are. Record that as the target.
    uint32_t current_csr = 0;
    bool current_present = false;
    std::string current_boot_args;
    if (!read_current_csr(opencore_qcow2, current_csr, current_present,
                          current_boot_args, error))
      return false;
    existing = TemporaryCsrState{};
    existing.vm_name = vm_name;
    existing.opencore_qcow2 = opencore_qcow2;
    existing.original_csr = 0;
    existing.original_present = true;
    existing.original_boot_args = current_boot_args;
    existing.applied_csr = current_csr;
    existing.applied_boot_args = current_boot_args;
    existing.temporary = true;
  }
  existing.pending_restore = true;
  existing.pending_apply = false;
  if (!save_temporary_csr_state(root, existing, error)) return false;
  state = existing;
  error.clear();
  return true;
}

namespace {
bool restore_csr_impl(const std::string& root, const std::string& vm_name,
                      std::string& error, bool& restored, bool force) {
  restored = false;
  TemporaryCsrState state;
  if (!load_temporary_csr_state(root, vm_name, state)) {
    error.clear();
    return true;  // nothing recorded: nothing to restore
  }
  if (!force && !state.temporary && !state.pending_restore) {
    clear_temporary_csr_state(root, vm_name);
    error.clear();
    return true;
  }
  uint32_t current_csr = 0;
  bool current_present = false;
  std::string current_boot_args;
  if (!read_current_csr(state.opencore_qcow2, current_csr, current_present,
                        current_boot_args, error))
    return false;
  const bool csr_changes =
      !current_present || current_csr != state.original_csr;
  const bool boot_changes = current_boot_args != state.original_boot_args;
  if (csr_changes || boot_changes) {
    std::string backup;
    if (!backup_opencore_image(state.opencore_qcow2, backup, error))
      return false;
    state.backup_path = backup;
    save_temporary_csr_state(root, state, error);
    error.clear();
  }
  std::string backup;
  // An originally-absent csr key is restored as an explicit 0 (SIP on);
  // there is no key-removal edit, and the effect is identical.
  if (csr_changes) {
    if (!opencore_set_csr_qcow2(state.opencore_qcow2, state.original_csr,
                                backup, error))
      return false;
  }
  if (boot_changes) {
    if (!opencore_set_boot_args_qcow2(state.opencore_qcow2,
                                      state.original_boot_args, backup,
                                      error))
      return false;
  }
  uint32_t back_csr = 0;
  bool back_present = false;
  std::string back_boot_args;
  if (!read_current_csr(state.opencore_qcow2, back_csr, back_present,
                        back_boot_args, error))
    return false;
  if (!back_present || back_csr != state.original_csr ||
      back_boot_args != state.original_boot_args) {
    error = "SIP restore did not verify on read-back; backup kept at " +
            state.backup_path;
    return false;
  }
  clear_temporary_csr_state(root, vm_name);
  restored = true;
  error.clear();
  return true;
}
}  // namespace

bool restore_temporary_csr(const std::string& root,
                           const std::string& vm_name, std::string& error,
                           bool& restored) {
  return restore_csr_impl(root, vm_name, error, restored, false);
}

bool restore_recorded_csr(const std::string& root,
                          const std::string& vm_name, std::string& error,
                          bool& restored) {
  return restore_csr_impl(root, vm_name, error, restored, true);
}

bool restore_temporary_csr(const std::string& root, std::string& error,
                           bool& restored) {
  TemporaryCsrState state;
  if (!load_temporary_csr_state(root, state)) {
    restored = false;
    error.clear();
    return true;
  }
  return restore_temporary_csr(root, state.vm_name, error, restored);
}

bool apply_pending_csr(const std::string& root, const std::string& vm_name,
                       std::string& error, bool& applied) {
  applied = false;
  TemporaryCsrState state;
  if (!load_temporary_csr_state(root, vm_name, state)) {
    error.clear();
    return true;
  }
  if (state.pending_restore) {
    bool restored = false;
    if (!restore_temporary_csr(root, vm_name, error, restored))
      return false;
    applied = true;
    return true;
  }
  if (!state.pending_apply) {
    error.clear();
    return true;
  }
  CsrOptions options;
  options.profile = state.pending_profile.empty() ? "custom"
                                                  : state.pending_profile;
  options.value = state.pending_csr;
  options.temporary = state.pending_temporary;
  options.boot_args = state.pending_boot_args;
  options.boot_args_set = state.pending_boot_args_set;
  options.boot_args_confirmed = true;  // confirmed when queued
  TemporaryCsrState done;
  if (!apply_temporary_csr(root, vm_name, state.opencore_qcow2, options,
                           done, error))
    return false;
  applied = true;
  return true;
}

}  // namespace lsm::runtime
