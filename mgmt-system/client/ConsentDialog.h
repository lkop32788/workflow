#pragma once

/*
 * ConsentDialog — platform-specific consent / notification dialog.
 *
 * Every sensitive remote-assistance action (desktop sharing, input control,
 * file push) must show a local dialog box so the end-user can explicitly
 * accept or decline.  The dialog MUST be modal and cannot be dismissed
 * programmatically — the remote operator has no way to auto-approve it.
 *
 * Platform support:
 *   Linux  — tries zenity, then kdialog, then a console yes/no prompt
 *   macOS  — uses osascript (AppleScript dialog)
 *   Others — falls back to the console prompt
 */

#include <string>
#include <cstdio>
#include <cstdlib>

#ifdef __APPLE__
#  include <cstring>
#endif

namespace ra {

// Show a yes/no dialog with the given title and message.
// Returns true  if the user clicked "Accept" / "Yes".
// Returns false if the user clicked "Decline" / "No", or on timeout.
inline bool show_consent_dialog(const std::string& title,
                                 const std::string& message)
{
#if defined(__linux__)
    // ── Try zenity (GNOME) ────────────────────────────────────────────────
    {
        char cmd[2048];
        snprintf(cmd, sizeof(cmd),
            "zenity --question --title=\"%s\" --text=\"%s\" 2>/dev/null",
            title.c_str(), message.c_str());
        int rc = system(cmd);
        if (rc != 127)  // 127 = command not found
            return (rc == 0);
    }
    // ── Try kdialog (KDE) ─────────────────────────────────────────────────
    {
        char cmd[2048];
        snprintf(cmd, sizeof(cmd),
            "kdialog --yesno \"%s\" --title \"%s\" 2>/dev/null",
            message.c_str(), title.c_str());
        int rc = system(cmd);
        if (rc != 127)
            return (rc == 0);
    }

#elif defined(__APPLE__)
    // ── macOS: AppleScript dialog ─────────────────────────────────────────
    {
        char cmd[2048];
        snprintf(cmd, sizeof(cmd),
            "osascript -e 'display dialog \"%s\" with title \"%s\" "
            "buttons {\"Decline\", \"Accept\"} default button \"Decline\"' "
            "2>/dev/null | grep -q 'Accept'",
            message.c_str(), title.c_str());
        int rc = system(cmd);
        return (rc == 0);
    }
#endif

    // ── Fallback: console prompt ──────────────────────────────────────────
    fprintf(stderr,
        "\n"
        "╔══════════════════════════════════════════╗\n"
        "║  %s\n"
        "║  %s\n"
        "║  Accept? [y/N]: ",
        title.c_str(), message.c_str());
    fflush(stderr);

    char buf[8] = {};
    if (!fgets(buf, sizeof(buf), stdin))
        return false;
    return (buf[0] == 'y' || buf[0] == 'Y');
}

// Show an informational notification (non-blocking where possible).
inline void show_notification(const std::string& title,
                               const std::string& message)
{
#if defined(__linux__)
    {
        char cmd[2048];
        snprintf(cmd, sizeof(cmd),
            "notify-send \"%s\" \"%s\" 2>/dev/null || true",
            title.c_str(), message.c_str());
        system(cmd);
        return;
    }
#elif defined(__APPLE__)
    {
        char cmd[2048];
        snprintf(cmd, sizeof(cmd),
            "osascript -e 'display notification \"%s\" with title \"%s\"'"
            " 2>/dev/null",
            message.c_str(), title.c_str());
        system(cmd);
        return;
    }
#endif
    fprintf(stderr, "[NOTIFY] %s: %s\n", title.c_str(), message.c_str());
}

} // namespace ra
