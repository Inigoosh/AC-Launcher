// Reads the public symbols from the game's acs.pdb and installs or removes the dbghelp fix.
#pragma once
static bool makeTable(const fs::path& pdb, const fs::path& out) {
    std::ifstream f(pdb, std::ios::binary);
    std::vector<char> d((std::istreambuf_iterator<char>(f)), {});
    if (d.size() < 56 || memcmp(d.data(), "Microsoft C/C++ MSF 7.00", 24)) return false;
    auto u32 = [](const std::vector<char>& v, size_t o) { uint32_t x = 0; if (o + 4 <= v.size()) memcpy(&x, v.data() + o, 4); return x; };
    auto u16 = [](const std::vector<char>& v, size_t o) { uint16_t x = 0; if (o + 2 <= v.size()) memcpy(&x, v.data() + o, 2); return x; };
    size_t bs = u32(d, 32), dirBytes = u32(d, 44), map = (size_t)u32(d, 52) * bs;
    if (bs < 512 || bs > 65536 || dirBytes > d.size()) return false;
    auto gather = [&](const std::vector<char>& list, size_t at, size_t size) {
        std::vector<char> r;
        for (size_t i = 0; r.size() < size; i++) {
            size_t off = (size_t)u32(list, at + i * 4) * bs, n = std::min(bs, size - r.size());
            if (off + n > d.size()) return std::vector<char>();
            r.insert(r.end(), d.begin() + off, d.begin() + off + n);
        }
        return r;
    };
    std::vector<char> dir = gather(d, map, dirBytes);
    uint32_t count = u32(dir, 0);
    if (!count || count > 65535) return false;
    auto stream = [&](uint32_t want) {
        size_t at = 4 + (size_t)count * 4;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t size = u32(dir, 4 + i * 4); if (size == 0xFFFFFFFF) size = 0;
            if (i == want) return size <= d.size() ? gather(dir, at, size) : std::vector<char>();
            at += ((size + bs - 1) / bs) * 4;
        }
        return std::vector<char>();
    };
    std::vector<char> info = stream(1), dbi = stream(3);
    if (info.size() < 28 || dbi.size() < 64) return false;
    size_t opt = 64;
    for (size_t o : { 24, 28, 32, 36, 40, 52 }) opt += u32(dbi, o);
    std::vector<char> sections = stream(u16(dbi, opt + 10)), syms = stream(u16(dbi, 20));
    if (sections.empty() || syms.empty()) return false;
    std::ofstream t(out);
    char line[32];
    for (int i = 0; i < 16; i++) { std::snprintf(line, sizeof(line), "%02x", (unsigned char)info[12 + i]); t << line; }
    t << "\n";
    size_t found = 0;
    for (size_t p = 0; p + 4 <= syms.size();) {
        size_t len = u16(syms, p), end = p + 2 + len;
        if (len < 2 || end > syms.size()) break;
        if (u16(syms, p + 2) == 0x110E && len > 12) {  // public symbol
            uint16_t seg = u16(syms, p + 12);
            if (seg && (size_t)seg * 40 <= sections.size()) {
                uint32_t rva = u32(sections, (seg - 1) * 40 + 12) + u32(syms, p + 8);
                std::snprintf(line, sizeof(line), "%x %d ", rva, (u32(syms, p + 4) & 2) ? 1 : 0);
                const char* name = syms.data() + p + 14;
                t << line; t.write(name, strnlen(name, end - p - 14)); t << "\n"; found++;
            }
        }
        p = end;
    }
    return found > 1000 && t.good();
}
static const wchar_t* APPKEY = L"Software\\Wine\\AppDefaults\\acs.exe\\DllOverrides";
static std::string installFix(const fs::path& game) {
    std::error_code ec;
    fs::path table = game / "acs.publics.tsv", dll = game / "dbghelp.dll";
    if (fs::exists(dll, ec) && !fs::exists(table, ec)) return "Another dbghelp.dll is already in the game folder.";
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(10));
    if (!r) return "The fix is missing from this build.";
    if (!makeTable(game / "acs.pdb", table)) { fs::remove(table, ec); return "Could not read acs.pdb."; }
    wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
    if (!fs::copy_file(fs::path(sys) / "dbghelp.dll", game / "dbghelp_wine.dll", fs::copy_options::overwrite_existing, ec))
        return "Could not copy the system dbghelp.dll.";
    std::ofstream o(dll, std::ios::binary);
    o.write((const char*)LockResource(LoadResource(nullptr, r)), SizeofResource(nullptr, r));
    if (!o.good()) return "Could not write dbghelp.dll. Close the game first.";
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, APPKEY, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr)) return "Could not set the Wine override.";
    const wchar_t v[] = L"native,builtin";
    RegSetValueExW(k, L"dbghelp", 0, REG_SZ, (const BYTE*)v, sizeof(v));
    RegSetValueExW(k, L"dwrite", 0, REG_SZ, (const BYTE*)v, sizeof(v));
    RegCloseKey(k);
    return "Fix installed. Launch the game.";
}
static std::string removeFix(const fs::path& game) {
    std::error_code ec;
    if (!fs::exists(game / "acs.publics.tsv", ec)) return "The fix is not installed.";
    for (const char* n : { "dbghelp.dll", "dbghelp_wine.dll", "acs_fix.log", "acs.publics.tsv" }) {
        fs::remove(game / n, ec);
        if (ec) return "Close the game and try again.";
    }
    RegDeleteKeyValueW(HKEY_CURRENT_USER, APPKEY, L"dbghelp");
    return "Fix removed.";
}
