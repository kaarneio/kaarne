// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/StopPolicy.hpp"

#include "kaarne/Platform/PlatformName.hpp"

#include <cstddef>
#include <string_view>

namespace kaarne::Orchestrator::StopPolicy
{
    namespace
    {
        // ---- Windows (moved VERBATIM from ProcessSupervisor.cpp's Windows arm) ------------

        // Never stopped: browsers, explorer, IDEs, the console hosts (one WindowsTerminal.exe hosts every console
        // window of the user) and the user's desktop app.
        constexpr std::string_view kWindowsHardBlocked[] = {
            "firefox.exe", "chrome.exe", "msedge.exe", "brave.exe", "opera.exe", "iexplore.exe",
            "explorer.exe", "clion64.exe", "clion.exe", "devenv.exe", "code.exe",
            "windowsterminal.exe", "openconsole.exe", "conhost.exe", "kaarne-desktop.exe",
        };

        // The kaarne- image names only; no old program name is trusted any more.
        constexpr std::string_view kWindowsTrusted[] = {
            "kaarne.exe", "kaarned.exe", "kaarne_tests.exe", "kaarne-interrupt-helper.exe",
            "kaarne-fake-claude-harness.exe", "cmd.exe", "ping.exe", "powershell.exe", "claude.exe",
            "node.exe", "git.exe",
        };

        constexpr std::string_view kWindowsShared[] = {"sccache.exe", "mspdbsrv.exe"};

        constexpr std::string_view kWindowsConsoleHosts[] = {"conhost.exe", "openconsole.exe"};

        // ---- Linux (Xorg/Xwayland, gnome-shell/kwin, sshd, systemd,
        // tmux/screen, terminals, browsers, IDEs) -- matched against the basename of /proc/<pid>/exe ----------
        constexpr std::string_view kLinuxHardBlocked[] = {
            // init / session / login infrastructure (incl. WSL's own /init)
            "init", "systemd", "sshd", "sshd-session", "login", "agetty", "su", "sudo", "dbus-daemon", "dbus-broker",
            "gdm", "gdm3", "sddm", "lightdm",
            // display servers and desktop shells / window managers
            "Xorg", "X", "Xwayland", "gnome-shell", "mutter", "kwin_x11", "kwin_wayland", "plasmashell", "weston",
            "sway", "Hyprland", "xfwm4", "nautilus", "dolphin",
            // terminal emulators and multiplexers
            "gnome-terminal-server", "gnome-terminal", "ptyxis", "kgx", "konsole", "xterm", "uxterm", "urxvt",
            "alacritty", "kitty", "wezterm", "wezterm-gui", "foot", "tilix", "terminator", "xfce4-terminal",
            "mate-terminal", "lxterminal", "qterminal", "tmux", "screen",
            // browsers
            "firefox", "firefox-bin", "firefox-esr", "chrome", "google-chrome", "chromium", "chromium-browser",
            "brave", "brave-browser", "msedge", "microsoft-edge", "opera",
            // IDEs / editors with their own process trees
            "code", "code-insiders", "codium", "clion", "clion.sh", "idea", "idea.sh",
            // the user's desktop app
            "kaarne-desktop",
        };

        constexpr std::string_view kLinuxTrusted[] = {
            "kaarne", "kaarned", "kaarne_tests", "kaarne-fake-claude-harness", "kaarne-fake-codex-app-server",
            "kaarne-test-selfsleep", "sh", "dash", "bash", "sleep", "cat", "claude", "node", "git",
        };

        constexpr std::string_view kLinuxShared[] = {"sccache"};

        [[nodiscard]] char fold_ascii(char c)
        {
            return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        }

        [[nodiscard]] bool equals_ascii_case_insensitive(std::string_view a, std::string_view b)
        {
            if (a.size() != b.size())
            {
                return false;
            }
            for (std::size_t i = 0; i < a.size(); ++i)
            {
                if (fold_ascii(a[i]) != fold_ascii(b[i]))
                {
                    return false;
                }
            }
            return true;
        }

        template <std::size_t N>
        [[nodiscard]] bool listed(std::string_view image, const std::string_view (&list)[N], Os os)
        {
            if (image.empty())
            {
                return false;
            }
            const std::string_view name = image_basename(image);
            for (const std::string_view entry : list)
            {
                if (os == Os::windows ? equals_ascii_case_insensitive(name, entry) : name == entry)
                {
                    return true;
                }
            }
            return false;
        }
    } // namespace

    Os current_os()
    {
        return std::string_view(Platform::platform_name()) == "windows" ? Os::windows : Os::linux_os;
    }

    std::string_view image_basename(std::string_view image)
    {
        const auto slash = image.find_last_of("\\/");
        return slash == std::string_view::npos ? image : image.substr(slash + 1);
    }

    bool is_hard_blocked_image(std::string_view image, Os os)
    {
        return os == Os::windows ? listed(image, kWindowsHardBlocked, os) : listed(image, kLinuxHardBlocked, os);
    }

    bool is_trusted_standin_image(std::string_view image, Os os)
    {
        return os == Os::windows ? listed(image, kWindowsTrusted, os) : listed(image, kLinuxTrusted, os);
    }

    bool is_shared_server_image(std::string_view image, Os os)
    {
        return os == Os::windows ? listed(image, kWindowsShared, os) : listed(image, kLinuxShared, os);
    }

    bool is_console_host_image(std::string_view image, Os os)
    {
        return os == Os::windows && listed(image, kWindowsConsoleHosts, os);
    }

    bool is_hard_blocked_image(std::string_view image) { return is_hard_blocked_image(image, current_os()); }
    bool is_trusted_standin_image(std::string_view image) { return is_trusted_standin_image(image, current_os()); }
    bool is_shared_server_image(std::string_view image) { return is_shared_server_image(image, current_os()); }
    bool is_console_host_image(std::string_view image) { return is_console_host_image(image, current_os()); }
} // namespace kaarne::Orchestrator::StopPolicy
