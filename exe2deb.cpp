// exe2deb: package a built Linux executable into a .deb (no /tmp usage).
// Usage:
//   exe2deb --input ./wt_corner_frame --name wt-corner-frame
//           --version 1.25.3521.0 --out-dir converter/build
//           --icon /usr/share/icons/hicolor/256x256/apps/windows-terminal.png
//           --depends "libgtk-3-0 (>= 3.24), libc6 (>= 2.34), libcairo2, libglib2.0-0"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

struct Options {
    std::string input;
    std::string outDir = ".";
    std::string name;        // empty -> derived from input basename
    std::string binaryName;  // empty -> input basename
    std::string version = "1.0.0";
    std::string arch = "amd64";
    std::string depends;
    std::string icon;
    std::string maintainer = "wt exe2deb <noreply@local>";
    std::string desktopName;
    std::string comment = "Packaged with exe2deb";
    std::string categories = "Utility;TerminalEmulator;";
    bool registerTerminal = false;   // register as x-terminal-emulator alternative
    int terminalPriority = 10;       // low: can be selected, does NOT become default
    std::string fontsDir;            // optional dir of .ttf files to bundle
    std::string assetsDir;           // optional dir of runtime assets to bundle
};

static void usage(const char* argv0) {
    std::cerr
        << "Usage: " << argv0 << " --input <exe> [options]\n\n"
        << "  --input <path>        Built executable to package (required)\n"
        << "  --out-dir <dir>       Output directory (default: .)\n"
        << "  --name <pkg>          Debian package name (default: derived from exe)\n"
        << "  --binary-name <name>  Installed name in /usr/bin (default: exe basename)\n"
        << "  --version <ver>       Package version (default: 1.0.0)\n"
        << "  --arch <arch>         Architecture (default: amd64)\n"
        << "  --depends <list>      Depends: line, e.g. \"libgtk-3-0, libc6\"\n"
        << "  --icon <png>          Icon PNG to install (256x256)\n"
        << "  --maintainer <text>   Maintainer field\n"
        << "  --desktop-name <text> Name in .desktop entry\n"
        << "  --comment <text>      Comment in .desktop entry\n"
        << "  --categories <text>   Categories in .desktop entry\n"
        << "  --register-x-terminal-emulator  Register /usr/bin/<bin> as an\n"
        << "                              x-terminal-emulator alternative (low\n"
        << "                              priority: does not become the default)\n"
        << "  --terminal-priority <n> Alternative priority (default: 10)\n"
        << "  --fonts-dir <dir>     Bundle *.ttf from dir into usr/share/fonts\n"
        << "  --assets-dir <dir>    Bundle runtime assets into usr/share/<pkg>\n"
        << "  --help                Show this help\n";
}

static std::string shellQuote(const std::string& s) {
    std::string out = "'";
    for (char c : s) out += (c == '\'') ? "'\\''" : std::string(1, c);
    return out + "'";
}

static int run(const std::string& cmd) {
    std::cout << "[cmd] " << cmd << "\n";
    return std::system(cmd.c_str());
}

static void writeFile(const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out << content;
}

// "wt_corner_frame" -> "wt-corner-frame"
static std::string sanitizePkgName(const std::string& in) {
    std::string out;
    for (char c : in) {
        char lc = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if ((lc >= 'a' && lc <= 'z') || (lc >= '0' && lc <= '9') || lc == '+' || lc == '.' || lc == '-')
            out += lc;
        else
            out += '-';
    }
    while (!out.empty() && out.front() >= '0' && out.front() <= '9') out.erase(out.begin());
    while (!out.empty() && (out.back() == '-' || out.back() == '.')) out.pop_back();
    if (out.empty()) out = "app";
    return out;
}

int main(int argc, char** argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&](const char* n) -> std::string {
            if (i + 1 >= argc) { std::cerr << "Missing value for " << n << "\n"; std::exit(2); }
            return argv[++i];
        };
        if (a == "--help" || a == "-h") { usage(argv[0]); return 0; }
        else if (a == "--input") opt.input = need("--input");
        else if (a == "--out-dir") opt.outDir = need("--out-dir");
        else if (a == "--name") opt.name = need("--name");
        else if (a == "--binary-name") opt.binaryName = need("--binary-name");
        else if (a == "--version") opt.version = need("--version");
        else if (a == "--arch") opt.arch = need("--arch");
        else if (a == "--depends") opt.depends = need("--depends");
        else if (a == "--icon") opt.icon = need("--icon");
        else if (a == "--maintainer") opt.maintainer = need("--maintainer");
        else if (a == "--desktop-name") opt.desktopName = need("--desktop-name");
        else if (a == "--comment") opt.comment = need("--comment");
        else if (a == "--categories") opt.categories = need("--categories");
        else if (a == "--register-x-terminal-emulator") opt.registerTerminal = true;
        else if (a == "--terminal-priority") opt.terminalPriority = std::stoi(need("--terminal-priority"));
        else if (a == "--fonts-dir") opt.fontsDir = need("--fonts-dir");
        else if (a == "--assets-dir") opt.assetsDir = need("--assets-dir");
        else { std::cerr << "Unknown argument: " << a << "\n"; usage(argv[0]); return 2; }
    }
    if (opt.input.empty()) { std::cerr << "Error: --input is required.\n\n"; usage(argv[0]); return 2; }

    fs::path input = fs::absolute(opt.input);
    fs::path outDir = fs::absolute(opt.outDir);
    if (!fs::exists(input) || !fs::is_regular_file(input)) {
        std::cerr << "Error: input not found: " << input << "\n"; return 1;
    }
    if (opt.binaryName.empty()) opt.binaryName = input.filename().string();
    if (opt.name.empty()) opt.name = sanitizePkgName(opt.binaryName);
    else opt.name = sanitizePkgName(opt.name);
    if (opt.desktopName.empty()) opt.desktopName = opt.binaryName;

    fs::path work = outDir / ".exe2deb-work";
    fs::path pkgRoot = work / "pkgroot";
    fs::path binDir = pkgRoot / "usr/bin";
    fs::path appsDir = pkgRoot / "usr/share/applications";
    fs::path debianDir = pkgRoot / "DEBIAN";
    fs::path iconDir = pkgRoot / "usr/share/icons/hicolor/256x256/apps";
    fs::path docDir = pkgRoot / "usr/share/doc" / opt.name;

    std::error_code ec;
    fs::remove_all(work, ec);
    fs::create_directories(binDir);
    fs::create_directories(appsDir);
    fs::create_directories(debianDir);
    fs::create_directories(docDir);

    // Binary -> /usr/bin/<binaryName> (0755)
    fs::path dstBin = binDir / opt.binaryName;
    fs::copy_file(input, dstBin, fs::copy_options::overwrite_existing);
    fs::permissions(dstBin,
                    fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                    fs::perms::others_read | fs::perms::others_exec,
                    fs::perm_options::replace);
    std::cout << "[copy] " << input << " -> " << dstBin << "\n";

    // Icon (optional)
    std::string iconName = "utilities-terminal";
    if (!opt.icon.empty()) {
        fs::path iconPath = fs::absolute(opt.icon);
        if (!fs::exists(iconPath)) { std::cerr << "Error: icon not found: " << iconPath << "\n"; return 1; }
        fs::create_directories(iconDir);
        fs::copy_file(iconPath, iconDir / (opt.binaryName + ".png"), fs::copy_options::overwrite_existing);
        iconName = opt.binaryName;
        std::cout << "[icon] " << iconPath << "\n";
    }

    // Fonts (optional): bundle *.ttf -> /usr/share/fonts/truetype/cascadia, refresh cache in postinst
    bool hasFonts = false;
    if (!opt.fontsDir.empty()) {
        fs::path srcFonts = fs::absolute(opt.fontsDir);
        if (!fs::is_directory(srcFonts)) { std::cerr << "Error: fonts dir not found: " << srcFonts << "\n"; return 1; }
        // Per-package font dir avoids file conflicts with other packages
        // that may also ship Cascadia (e.g. windows-terminal-assets).
        fs::path dstFonts = pkgRoot / "usr/share/fonts/truetype" / opt.name;
        fs::create_directories(dstFonts);
        for (auto& e : fs::directory_iterator(srcFonts)) {
            if (!e.is_regular_file()) continue;
            std::string n = e.path().filename().string();
            std::string lower = n;
            std::transform(lower.begin(), lower.end(), lower.begin(),
                           [](unsigned char c) { return std::tolower(c); });
            if (lower.size() >= 4 && lower.substr(lower.size() - 4) == ".ttf") {
                fs::copy_file(e.path(), dstFonts / n, fs::copy_options::overwrite_existing);
                hasFonts = true;
                std::cout << "[font] " << e.path().filename().string() << "\n";
            }
        }
    }

    // Runtime assets (optional): bundle directory contents into /usr/share/<pkg>
    if (!opt.assetsDir.empty()) {
        fs::path srcAssets = fs::absolute(opt.assetsDir);
        if (!fs::is_directory(srcAssets)) { std::cerr << "Error: assets dir not found: " << srcAssets << "\n"; return 1; }
        fs::path dstAssets = pkgRoot / "usr/share" / opt.name;
        fs::create_directories(dstAssets);
        for (auto& e : fs::recursive_directory_iterator(srcAssets)) {
            fs::path rel = fs::relative(e.path(), srcAssets);
            fs::path dst = dstAssets / rel;
            if (e.is_directory()) {
                fs::create_directories(dst);
            } else if (e.is_regular_file()) {
                fs::create_directories(dst.parent_path());
                fs::copy_file(e.path(), dst, fs::copy_options::overwrite_existing);
            }
        }
        std::cout << "[assets] " << srcAssets << " -> usr/share/" << opt.name << "\n";
    }

    // Desktop entry
    std::ostringstream desktop;
    desktop << "[Desktop Entry]\n"
            << "Name=" << opt.desktopName << "\n"
            << "Comment=" << opt.comment << "\n"
            << "Exec=" << opt.binaryName << "\n"
            << "Icon=" << iconName << "\n"
            << "Terminal=false\n"
            << "Type=Application\n"
            << "Categories=" << opt.categories << "\n";
    writeFile(appsDir / (opt.name + ".desktop"), desktop.str());

    // Control file
    std::ostringstream control;
    control << "Package: " << opt.name << "\n"
            << "Version: " << opt.version << "\n"
            << "Section: utils\n"
            << "Priority: optional\n"
            << "Architecture: " << opt.arch << "\n"
            << "Maintainer: " << opt.maintainer << "\n";
    if (!opt.depends.empty()) control << "Depends: " << opt.depends << "\n";
    control << "Description: " << opt.binaryName << " (packaged with exe2deb)\n"
            << " Built Linux executable packaged into a .deb with exe2deb.\n"
            << " Install with: sudo dpkg -i " << opt.name << "_" << opt.version << "_" << opt.arch << ".deb\n"
            << " Run with: " << opt.binaryName << "\n";
    writeFile(debianDir / "control", control.str());

    // Maintainer scripts (optional). Registration uses a LOW priority and
    // manual mode on most systems, so installing does NOT make this the
    // default terminal; it only makes it selectable afterwards.
    if (opt.registerTerminal || hasFonts) {
        auto makeExec = [](const fs::path& p) {
            fs::permissions(p,
                            fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                            fs::perms::others_read | fs::perms::others_exec,
                            fs::perm_options::replace);
        };
        std::ostringstream postinst;
        postinst << "#!/bin/sh\nset -e\n";
        if (opt.registerTerminal) {
            postinst << "if command -v update-alternatives >/dev/null 2>&1; then\n"
                     << "  update-alternatives --install /usr/bin/x-terminal-emulator x-terminal-emulator /usr/bin/"
                     << opt.binaryName << " " << opt.terminalPriority << " >/dev/null 2>&1 || true\n"
                     << "fi\n";
        }
        if (hasFonts) {
            postinst << "if command -v fc-cache >/dev/null 2>&1; then\n"
                     << "  fc-cache -f /usr/share/fonts/truetype/" << opt.name << " >/dev/null 2>&1 || true\nfi\n";
        }
        postinst << "exit 0\n";
        writeFile(debianDir / "postinst", postinst.str());
        makeExec(debianDir / "postinst");

        std::ostringstream postrm;
        postrm << "#!/bin/sh\nset -e\n"
               << "case \"$1\" in\n  remove|purge)\n";
        if (opt.registerTerminal) {
            postrm << "    if command -v update-alternatives >/dev/null 2>&1; then\n"
                   << "      update-alternatives --remove x-terminal-emulator /usr/bin/"
                   << opt.binaryName << " >/dev/null 2>&1 || true\n"
                   << "    fi\n";
        }
        if (hasFonts) {
            postrm << "    if command -v fc-cache >/dev/null 2>&1; then\n"
                   << "      fc-cache -f /usr/share/fonts/truetype/" << opt.name << " >/dev/null 2>&1 || true\n"
                   << "    fi\n";
        }
        postrm << "    ;;\nesac\nexit 0\n";
        writeFile(debianDir / "postrm", postrm.str());
        makeExec(debianDir / "postrm");
        std::cout << "[scripts] postinst/postrm written"
                  << (opt.registerTerminal ? " (x-terminal-emulator priority=" + std::to_string(opt.terminalPriority) + ")" : "")
                  << "\n";
    }

    // Build .deb (workdir is inside out-dir; no /tmp)
    fs::create_directories(outDir);
    fs::path debOut = outDir / (opt.name + "_" + opt.version + "_" + opt.arch + ".deb");
    std::string cmd = "dpkg-deb --build --root-owner-group " + shellQuote(pkgRoot.string()) +
                      " " + shellQuote(debOut.string());
    if (run(cmd) != 0) { std::cerr << "Error: dpkg-deb failed.\n"; return 1; }

    fs::remove_all(work, ec);
    if (ec) std::cerr << "[warn] could not remove work dir: " << work << "\n";
    else std::cout << "[clean] removed work dir: " << work << "\n";

    std::cout << "\n[done] Deb created: " << debOut << "\n";
    std::cout << "[install] sudo dpkg -i " << debOut << "\n";
    std::cout << "[run] " << opt.binaryName << "\n";
    return 0;
}
