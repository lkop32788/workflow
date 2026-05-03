/*
 * Remote Assistance Client Agent
 * ─────────────────────────────────────────────────────────────────────────────
 * Usage:
 *   ra-client <server-host> [server-tcp-port]
 *   ra-client 192.168.1.10           # port defaults to 9090
 *   ra-client 192.168.1.10 9090
 *
 * The agent:
 *  1. Connects to the RA server and registers itself (hostname, OS, username).
 *  2. Sends periodic heartbeats; processes commands embedded in each response.
 *  3. Shows consent dialogs before allowing desktop/control/file sessions.
 *  4. Forwards keyboard input (stdin) as chat messages to the operator.
 *  5. Captures and uploads screen frames when in an active desktop session.
 *
 * Screen capture:
 *   The default capture stub returns an empty frame.  Implement real capture
 *   for your target platform and call Connection::set_capture_func().
 *   On Linux (X11): use XGetImage + libjpeg to encode + base64.
 *   On macOS: use CGDisplayCreateImage + ImageIO + base64.
 *   On Windows: use BitBlt / DXGI + libjpeg + base64.
 * ─────────────────────────────────────────────────────────────────────────────
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <string>
#include <thread>

#include "Connection.h"

using namespace ra;

// ─── Stub screen capture ─────────────────────────────────────────────────────
// Replace this function with a real platform-specific implementation.
static bool stub_capture(std::string& /*out_b64_jpeg*/)
{
    // A real implementation would:
    //   1. Capture the screen pixels.
    //   2. JPEG-compress the image.
    //   3. Base64-encode the JPEG bytes into out_b64_jpeg.
    //   4. Return true on success.
    return false;  // disabled by default
}

// ─── System info helpers ──────────────────────────────────────────────────────
static std::string get_hostname()
{
    char buf[256] = "unknown";
    gethostname(buf, sizeof(buf));
    return buf;
}

static std::string get_username()
{
    const char *u = getenv("USER");
    if (!u) u = getenv("LOGNAME");
    return u ? u : "unknown";
}

static std::string get_os_version()
{
#if defined(__linux__)
    // Try to read /etc/os-release
    FILE *fp = fopen("/etc/os-release", "r");
    if (fp) {
        char line[256];
        while (fgets(line, sizeof(line), fp)) {
            if (strncmp(line, "PRETTY_NAME=", 12) == 0) {
                fclose(fp);
                std::string v = line + 12;
                // Strip quotes and trailing newline
                while (!v.empty() && (v.back() == '\n' || v.back() == '"'))
                    v.pop_back();
                if (!v.empty() && v.front() == '"')
                    v = v.substr(1);
                return v;
            }
        }
        fclose(fp);
    }
    return "Linux";
#elif defined(__APPLE__)
    return "macOS";
#else
    return "Unknown OS";
#endif
}

// ─── Global connection pointer for signal handler ─────────────────────────────
static Connection *g_conn = nullptr;

static void sig_handler(int /*signo*/)
{
    if (g_conn) g_conn->stop();
}

// ─── STDIN reader thread (for sending chat from terminal) ─────────────────────
static void stdin_reader(Connection *conn)
{
    char buf[1024];
    while (fgets(buf, sizeof(buf), stdin)) {
        std::string line = buf;
        // Strip trailing newline
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
            line.pop_back();
        if (!line.empty())
            conn->send_chat(line);
    }
    conn->stop();
}

// ─── main ─────────────────────────────────────────────────────────────────────
int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <server-host> [server-tcp-port]\n", argv[0]);
        return 1;
    }

    std::string    host = argv[1];
    unsigned short port = (argc >= 3) ? (unsigned short)atoi(argv[2]) : 9090;

    // Build a unique client_id: hostname + "-" + pid
    char pid_buf[32];
    snprintf(pid_buf, sizeof(pid_buf), "%d", (int)getpid());
    std::string client_id = get_hostname() + "-" + pid_buf;

    fprintf(stdout,
        "Remote Assistance Client Agent\n"
        "  Server     : %s:%u\n"
        "  Client ID  : %s\n"
        "  Username   : %s\n"
        "  OS         : %s\n"
        "Type text and press Enter to send a chat message.\n"
        "Press Ctrl-C to disconnect.\n\n",
        host.c_str(), port,
        client_id.c_str(),
        get_username().c_str(),
        get_os_version().c_str());

    signal(SIGINT,  sig_handler);
    signal(SIGTERM, sig_handler);

    Connection conn(host, port, client_id,
                    get_hostname(), get_os_version(), get_username());

    conn.set_capture_func(stub_capture);
    g_conn = &conn;

    // Start STDIN chat reader in a background thread.
    std::thread reader(stdin_reader, &conn);
    reader.detach();

    // run() blocks until stop() is called (Ctrl-C or server disconnect).
    conn.run();

    fprintf(stdout, "Disconnected.\n");
    return 0;
}
