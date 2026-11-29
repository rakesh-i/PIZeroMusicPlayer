// mt.cpp - OLED + keypad MP3 player for Raspberry Pi Zero W
//
// Plays every .mp3 under MUSIC_DIR through mpg123 into the audio user's
// PipeWire session, shows it on a 128x64 SSD1306 OLED, and is driven by a
// phone-style keypad. Has menus to pick Bluetooth headphones and the audio
// output.
//
// Keypad (7 and 0 are not wired):
//
//   [1] BT menu   [2] Vol+ / Up      [3] Audio menu
//   [4] Prev/Back [5] Play / Select  [6] Next / Select
//   [7] -         [8] Vol- / Down    [9] Song list (+ shuffle)
//
// Build on the Pi:
//   g++ -O2 -o mt mt.cpp -lpigpiod_if2 -lssd1306 -lbcm2835 -li2c -lrt -pthread -latomic

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <numeric>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <pigpiod_if2.h>

#include "ArduiPi_SSD1306.h"
#include "Adafruit_GFX.h"
#include "Adafruit_SSD1306.h"

// The ArduiPi headers define these as macros, which breaks the std:: versions.
#undef min
#undef max
#undef swap

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

// ================================================================ config ===
static const char* MUSIC_DIR         = "/home/rakesh/Music";
static const char* CONFIG_FILE       = "/home/rakesh/.config/mt.conf";
static const char* AUDIO_USER        = "rakesh";             // owns the PipeWire session
static const char* DEFAULT_BT_DEVICE = "41:42:D8:BC:9E:B0";  // Airdopes 393ANC

// Keypad: BCM GPIO of each key (found with tools/find_buttons.py).
static const int KEY1 = 6, KEY2 = 4, KEY3 = 13, KEY4 = 17, KEY5 = 22, KEY6 = 5, KEY8 = 27, KEY9 = 23;

static const int BTN_BT_MENU    = KEY1;
static const int BTN_UP         = KEY2;  // volume up / menu up
static const int BTN_AUDIO_MENU = KEY3;
static const int BTN_PREV       = KEY4;  // previous / menu back
static const int BTN_PLAY       = KEY5;  // play-pause / menu select
static const int BTN_NEXT       = KEY6;  // next / menu select
static const int BTN_DOWN       = KEY8;  // volume down / menu down
static const int BTN_SONGS      = KEY9;  // song list menu (shuffle is its first item)

static const int ALL_BUTTONS[]    = {KEY1, KEY2, KEY3, KEY4, KEY5, KEY6, KEY8, KEY9};
static const int REPEAT_BUTTONS[] = {BTN_UP, BTN_DOWN};  // auto-repeat when held

static const int    VOLUME_STEP_PERCENT = 5;
static const double PREV_RESTART_SECS   = 3.0;   // "prev" after this restarts the song
static const int    MAX_FAILS_PER_SONG  = 3;     // then skip to the next song
static const double MENU_TIMEOUT_SECS   = 30.0;  // idle menus close themselves

// ================================================================= state ===
static std::atomic<bool> running{true};
static std::atomic<bool> bt_connected{false};  // any Bluetooth device connected
static std::atomic<bool> job_active{false};    // a Bluetooth job is running

// Audio user (mpg123 and pactl run as this user, the player runs as root).
static uid_t                    audio_uid;
static gid_t                    audio_gid;
static std::vector<gid_t>       audio_groups;
static std::vector<std::string> child_env;
static std::vector<char*>       child_envp;

// Settings saved in CONFIG_FILE.
static std::mutex  cfg_mx;
static std::string cfg_bt_device = DEFAULT_BT_DEVICE;  // auto-reconnect target, "" = none
static bool        shuffle_on = false;
static std::atomic<int> cfg_volume{-1};  // last volume set with the keys, -1 = none

static Adafruit_SSD1306 display;
static bool oled_ok = false;

// Playlist and play order.
static std::vector<fs::path> playlist;
static std::vector<size_t>   order;  // playlist indices in play order
static size_t                pos = 0;  // position in order
static size_t                current = 0;  // playlist index being played
static std::mt19937          rng{std::random_device{}()};

// Player: one long-running "mpg123 -R" (remote control mode). Songs are
// switched with LOAD, so the audio stream to PipeWire/Bluetooth stays open.
static pid_t             mpg_pid = -1;
static int               mpg_in = -1, mpg_out = -1;  // its stdin / stdout
static std::string       mpg_buf;                    // partial output line
static bool              loaded = false;   // a song is playing or paused
static bool              paused = false;
static bool              awaiting_start = false;  // LOAD sent, no "@S" yet
static long              sample_rate = 0;
static double            position = 0;   // seconds, from mpg123 "SAMPLE"
static double            duration = 0;   // seconds
static Clock::time_point last_sample_query;

static int               fail_count = 0;
static bool              retry_pending = false;
static Clock::time_point retry_at;

// Pop-up message.
static std::string       toast_text;
static Clock::time_point toast_until;

// ============================================================== helpers ===
static double secs_since(Clock::time_point t) {
    return std::chrono::duration<double>(Clock::now() - t).count();
}

static int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               Clock::now().time_since_epoch()).count();
}

static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static std::string shell_quote(const std::string& s) {
    std::string out = "'";
    for (char c : s) out += (c == '\'') ? std::string("'\\''") : std::string(1, c);
    return out + "'";
}

static bool is_mac(const std::string& s) {
    if (s.size() != 17) return false;
    for (size_t i = 0; i < 17; i++) {
        if (i % 3 == 2) { if (s[i] != ':') return false; }
        else if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

static void toast(const std::string& text, double secs = 2.0) {
    toast_text = text;
    toast_until = Clock::now() + std::chrono::milliseconds((int)(secs * 1000));
}

// Run a shell command as root, return its output (stdout+stderr).
static std::string run_shell(const std::string& cmd, int* rc = nullptr) {
    std::string out;
    FILE* f = popen((cmd + " 2>&1").c_str(), "r");
    if (!f) { if (rc) *rc = -1; return out; }
    char buf[512];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    int st = pclose(f);
    if (rc) *rc = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    return out;
}

// ============================================================ audio user ===
static bool prepare_audio_user() {
    passwd* pw = getpwnam(AUDIO_USER);
    if (!pw) return false;
    audio_uid = pw->pw_uid;
    audio_gid = pw->pw_gid;

    int ng = 32;
    audio_groups.resize(ng);
    if (getgrouplist(AUDIO_USER, audio_gid, audio_groups.data(), &ng) < 0) {
        audio_groups.resize(ng);
        getgrouplist(AUDIO_USER, audio_gid, audio_groups.data(), &ng);
    }
    audio_groups.resize(ng);

    // Environment for children, built here because only async-signal-safe
    // calls are allowed between fork() and exec() in a threaded program.
    for (char** e = environ; *e; ++e) {
        std::string v = *e;
        if (v.rfind("HOME=", 0) == 0 || v.rfind("XDG_RUNTIME_DIR=", 0) == 0 ||
            v.rfind("PULSE_SERVER=", 0) == 0 || v.rfind("USER=", 0) == 0 ||
            v.rfind("LOGNAME=", 0) == 0)
            continue;
        child_env.push_back(v);
    }
    child_env.push_back(std::string("HOME=") + pw->pw_dir);
    child_env.push_back(std::string("USER=") + AUDIO_USER);
    child_env.push_back(std::string("LOGNAME=") + AUDIO_USER);
    child_env.push_back("XDG_RUNTIME_DIR=/run/user/" + std::to_string(audio_uid));
    for (auto& s : child_env) child_envp.push_back(const_cast<char*>(s.c_str()));
    child_envp.push_back(nullptr);
    return true;
}

// Start a program as the audio user. stdout goes to out_fd and stdin comes
// from in_fd (/dev/null when -1).
static pid_t spawn_as_audio_user(const std::vector<std::string>& args, int out_fd = -1,
                                 int in_fd = -1) {
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    pid_t pid = fork();
    if (pid != 0) return pid;

    if (getuid() == 0) {
        if (setgroups(audio_groups.size(), audio_groups.data()) != 0 ||
            setgid(audio_gid) != 0 || setuid(audio_uid) != 0)
            _exit(126);
    }
    int devnull = open("/dev/null", O_RDWR);
    dup2(in_fd >= 0 ? in_fd : devnull, STDIN_FILENO);
    dup2(out_fd >= 0 ? out_fd : devnull, STDOUT_FILENO);
    dup2(devnull, STDERR_FILENO);
    execvpe(argv[0], argv.data(), child_envp.data());
    _exit(127);
}

static void run_as_audio_user(const std::vector<std::string>& args) {
    pid_t pid = spawn_as_audio_user(args);
    if (pid > 0) waitpid(pid, nullptr, 0);
}

static std::string capture_as_audio_user(const std::vector<std::string>& args) {
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) return "";
    pid_t pid = spawn_as_audio_user(args, fds[1]);
    close(fds[1]);
    std::string out;
    char buf[512];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof buf)) > 0) out.append(buf, n);
    close(fds[0]);
    if (pid > 0) waitpid(pid, nullptr, 0);
    return out;
}

// ================================================================ config ===
static void load_config() {
    std::ifstream f(CONFIG_FILE);
    std::string line;
    std::lock_guard<std::mutex> lk(cfg_mx);
    while (std::getline(f, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
        if (k == "shuffle") shuffle_on = (v == "1");
        else if (k == "bt_device") cfg_bt_device = is_mac(v) ? v : "";
        else if (k == "volume") cfg_volume = std::clamp(atoi(v.c_str()), -1, 100);
    }
}

static void save_config() {
    std::lock_guard<std::mutex> lk(cfg_mx);
    std::ofstream f(CONFIG_FILE);
    f << "shuffle=" << (shuffle_on ? 1 : 0) << "\n";
    f << "bt_device=" << cfg_bt_device << "\n";
    f << "volume=" << cfg_volume << "\n";
    f.close();
    if (chown(CONFIG_FILE, audio_uid, audio_gid) != 0) { /* not fatal */ }
}

static std::string get_bt_device() {
    std::lock_guard<std::mutex> lk(cfg_mx);
    return cfg_bt_device;
}

static void set_bt_device(const std::string& mac) {
    {
        std::lock_guard<std::mutex> lk(cfg_mx);
        cfg_bt_device = mac;
    }
    save_config();
}

// ============================================================= playlist ===
static void build_order(long first) {  // first: playlist index to keep current, or -1
    size_t n = playlist.size();
    order.resize(n);
    std::iota(order.begin(), order.end(), 0);
    pos = 0;
    if (n == 0) return;
    if (shuffle_on) {
        std::shuffle(order.begin(), order.end(), rng);
        if (first >= 0) std::iter_swap(order.begin(), std::find(order.begin(), order.end(), (size_t)first));
    } else if (first >= 0 && (size_t)first < n) {
        pos = first;
    }
}

static void scan_music() {
    playlist.clear();
    std::error_code ec;
    if (fs::is_directory(MUSIC_DIR, ec)) {
        for (auto it = fs::recursive_directory_iterator(
                 MUSIC_DIR, fs::directory_options::skip_permission_denied, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (ec) break;
            std::string ext = it->path().extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
            if (it->is_regular_file(ec) && ext == ".mp3") playlist.push_back(it->path());
        }
    }
    std::sort(playlist.begin(), playlist.end());
    build_order(-1);
}

static double read_duration(const fs::path& p) {
    std::string out = run_shell("mp3info -p '%S' " + shell_quote(p.string()));
    double secs = 0;
    if (sscanf(out.c_str(), "%lf", &secs) != 1) secs = 0;
    return secs;
}

// ======================================================= mpg123 process ===
static void mpg_send(const std::string& cmd) {
    if (mpg_in < 0) return;
    std::string line = cmd + "\n";
    if (write(mpg_in, line.data(), line.size()) < 0) { /* process died; reaped in poll */ }
}

static bool start_mpg123() {
    int in[2], out[2];
    if (pipe2(in, O_CLOEXEC) != 0) return false;
    if (pipe2(out, O_CLOEXEC) != 0) { close(in[0]); close(in[1]); return false; }
    mpg_pid = spawn_as_audio_user({"mpg123", "-R", "-o", "pulse"}, out[1], in[0]);
    close(in[0]);
    close(out[1]);
    if (mpg_pid < 0) { close(in[1]); close(out[0]); return false; }
    mpg_in = in[1];
    mpg_out = out[0];
    fcntl(mpg_out, F_SETFL, fcntl(mpg_out, F_GETFL) | O_NONBLOCK);
    mpg_buf.clear();
    mpg_send("SILENCE");  // no per-frame progress spam; we ask with SAMPLE
    return true;
}

static void close_mpg_fds() {
    if (mpg_in >= 0) close(mpg_in);
    if (mpg_out >= 0) close(mpg_out);
    mpg_in = mpg_out = -1;
}

static void stop_mpg123() {
    if (mpg_pid <= 0) return;
    mpg_send("QUIT");
    close_mpg_fds();
    for (int i = 0; i < 20 && waitpid(mpg_pid, nullptr, WNOHANG) == 0; i++) usleep(50000);
    if (waitpid(mpg_pid, nullptr, WNOHANG) == 0) {
        kill(mpg_pid, SIGKILL);
        waitpid(mpg_pid, nullptr, 0);
    }
    mpg_pid = -1;
}

// ============================================================= playback ===
static double elapsed() {
    if (!loaded) return 0;
    return (duration > 0 && position > duration) ? duration : position;
}

static void play_pos(size_t p) {
    retry_pending = false;
    if (playlist.empty()) return;
    if (mpg_pid <= 0 && !start_mpg123()) {
        toast("Can't start mpg123", 3);
        return;
    }

    pos = p % order.size();
    current = order[pos];
    const fs::path& song = playlist[current];
    duration = read_duration(song);
    position = 0;
    loaded = true;
    paused = false;
    awaiting_start = true;
    mpg_send("LOAD " + song.string());
    std::cout << "Playing " << (current + 1) << "/" << playlist.size() << ": " << song << std::endl;
}

static void next_song() {
    fail_count = 0;
    if (playlist.empty()) return;
    if (pos + 1 >= order.size()) {  // end of list: rescan (new files, new shuffle)
        scan_music();
        play_pos(0);
    } else {
        play_pos(pos + 1);
    }
}

static void prev_song() {
    fail_count = 0;
    if (playlist.empty()) return;
    if (loaded && elapsed() > PREV_RESTART_SECS)
        play_pos(pos);
    else
        play_pos(pos == 0 ? order.size() - 1 : pos - 1);
}

static void toggle_pause() {
    if (!loaded) {
        fail_count = 0;
        play_pos(pos);
        return;
    }
    mpg_send("PAUSE");  // toggles; mpg123 confirms with "@P 1" / "@P 2"
    paused = !paused;
}

static void toggle_shuffle() {
    shuffle_on = !shuffle_on;
    build_order(playlist.empty() ? -1 : (long)current);  // current song keeps playing
    save_config();
    toast(shuffle_on ? "Shuffle on" : "Shuffle off");
}

// ================================================================ volume ===
// Each pactl call takes ~0.4 s on a Pi Zero, so volume changes happen on a
// worker thread. The screen shows the expected volume at once, and presses
// that arrive while pactl is busy are merged into a single change.
static std::mutex              vol_mx;
static std::condition_variable vol_cv;
static int                     vol_pending = 0;     // % not yet sent to PipeWire
static int                     vol_inflight = 0;    // % being sent right now
static int                     vol_known = -1;      // last volume read back
static bool                    vol_refresh = true;  // re-read (e.g. new output)
static bool                    vol_restore = true;  // apply the saved volume
static std::atomic<int64_t>    vol_restore_due_ms{0};  // restore at this time (0 = no)

static int read_volume() {
    std::string out = capture_as_audio_user({"pactl", "get-sink-volume", "@DEFAULT_SINK@"});
    size_t pct = out.find('%');
    if (pct == std::string::npos || pct == 0) return -1;
    size_t start = out.find_last_not_of("0123456789", pct - 1) + 1;
    return atoi(out.substr(start, pct - start).c_str());
}

static void request_volume_refresh() {
    std::lock_guard<std::mutex> lk(vol_mx);
    vol_refresh = true;
    vol_cv.notify_one();
}

static void volume_loop() {
    while (running) {
        int delta;
        bool refresh, restore;
        {
            std::unique_lock<std::mutex> lk(vol_mx);
            vol_cv.wait_for(lk, std::chrono::milliseconds(250),
                            [] { return vol_pending != 0 || vol_refresh || vol_restore; });
            int64_t due = vol_restore_due_ms;
            if (due && now_ms() >= due) {
                vol_restore_due_ms = 0;
                vol_restore = true;
            }
            delta = vol_pending;
            vol_pending = 0;
            vol_inflight = delta;
            refresh = vol_refresh;
            restore = vol_restore;
            vol_refresh = vol_restore = false;
        }
        int saved = cfg_volume;
        if (restore && saved >= 0 && !delta) {
            // Bluetooth headphones report their own (often maximum) volume
            // when they connect, so put back the one chosen with the keys.
            run_as_audio_user({"pactl", "set-sink-volume", "@DEFAULT_SINK@",
                               std::to_string(saved) + "%"});
        }
        if (delta) {
            std::string arg = (delta > 0 ? "+" : "") + std::to_string(delta) + "%";
            run_as_audio_user({"pactl", "set-sink-volume", "@DEFAULT_SINK@", arg});
        }
        if (delta || refresh || restore) {
            int v = read_volume();
            {
                std::lock_guard<std::mutex> lk(vol_mx);
                if (v >= 0) vol_known = v;
                vol_inflight = 0;
            }
            if (delta && v >= 0 && v != cfg_volume) {  // remember what the keys set
                cfg_volume = v;
                save_config();
            }
        }
    }
}

// Watches PipeWire for a new output or a changed default output (headphones
// connecting, output switched) and asks volume_loop to restore the volume.
static void audio_events_loop() {
    while (running) {
        int fds[2];
        if (pipe2(fds, O_CLOEXEC) != 0) { sleep(3); continue; }
        pid_t pid = spawn_as_audio_user({"pactl", "subscribe"}, fds[1]);
        close(fds[1]);
        FILE* f = fdopen(fds[0], "r");
        if (!f) { close(fds[0]); if (pid > 0) { kill(pid, SIGTERM); waitpid(pid, nullptr, 0); } sleep(3); continue; }

        char line[256];
        while (running && fgets(line, sizeof line, f)) {
            bool new_sink = strstr(line, "'new' on sink #") != nullptr;
            bool server   = strstr(line, "'change' on server") != nullptr;  // default changed
            if (!new_sink && !server) continue;
            // Events come in bursts (profiles, routes): restore once, 1.5 s
            // after the last one.
            vol_restore_due_ms = now_ms() + 1500;
        }
        fclose(f);
        if (pid > 0) { kill(pid, SIGTERM); waitpid(pid, nullptr, 0); }
        if (running) sleep(3);  // PipeWire restarted or not up yet: retry
    }
}

static void change_volume(int delta) {
    int shown;
    {
        std::lock_guard<std::mutex> lk(vol_mx);
        int base = (vol_known < 0 ? 50 : vol_known) + vol_inflight + vol_pending;
        int target = std::clamp(base + delta, 0, 100);
        vol_pending += target - base;
        shown = target;
    }
    vol_cv.notify_one();
    toast("Volume " + std::to_string(shown) + "%", 1.0);
}

// A song failed (bad file, audio not ready at boot, mpg123 died): retry it a
// few times, then skip it.
static void song_failed(const std::string& why) {
    loaded = false;
    paused = false;
    awaiting_start = false;
    if (playlist.empty()) return;
    fail_count++;
    std::cerr << "Failed on " << playlist[current] << ": " << why << " (attempt " << fail_count << ")\n";
    if (fail_count >= MAX_FAILS_PER_SONG) {
        fail_count = 0;
        pos = (pos + 1) % order.size();
    }
    toast("Audio error, retry..", 3);
    retry_pending = true;
    retry_at = Clock::now() + std::chrono::seconds(3);
}

static void handle_mpg_line(const std::string& line) {
    if (line.rfind("@S ", 0) == 0) {  // stream info: the new song started
        std::istringstream in(line);
        std::string tag, ver, layer;
        long rate = 0;
        in >> tag >> ver >> layer >> rate;
        if (rate > 0) sample_rate = rate;
        awaiting_start = false;
        fail_count = 0;
    } else if (line.rfind("@SAMPLE ", 0) == 0) {
        long long cur = 0, total = 0;
        if (sscanf(line.c_str(), "@SAMPLE %lld %lld", &cur, &total) == 2 && sample_rate > 0) {
            position = (double)cur / sample_rate;
            if (duration <= 0 && total > 0) duration = (double)total / sample_rate;
        }
    } else if (line == "@P 0") {  // stopped: the song reached its end
        if (loaded && !awaiting_start) {
            loaded = false;
            next_song();
        }
    } else if (line == "@P 1") {
        paused = true;
    } else if (line == "@P 2") {
        paused = false;
    } else if (line.rfind("@E ", 0) == 0) {
        if (awaiting_start) song_failed(line.substr(3));
        else std::cerr << "mpg123: " << line << std::endl;
    }
}

static void poll_player() {
    if (mpg_pid <= 0) return;

    char buf[1024];
    ssize_t n;
    while ((n = read(mpg_out, buf, sizeof buf)) > 0) {
        mpg_buf.append(buf, n);
        size_t nl;
        while ((nl = mpg_buf.find('\n')) != std::string::npos) {
            std::string line = trim(mpg_buf.substr(0, nl));
            mpg_buf.erase(0, nl + 1);
            if (!line.empty()) handle_mpg_line(line);
        }
    }

    if (waitpid(mpg_pid, nullptr, WNOHANG) == mpg_pid) {  // mpg123 exited
        mpg_pid = -1;
        close_mpg_fds();
        if (loaded) song_failed("mpg123 exited");
        return;
    }

    // Ask for the playback position a few times a second.
    if (loaded && !paused && !awaiting_start && secs_since(last_sample_query) > 0.25) {
        last_sample_query = Clock::now();
        mpg_send("SAMPLE");
    }
}

// ======================================================== audio outputs ===
struct Sink { std::string name, desc; };

static std::vector<Sink> list_sinks() {
    std::vector<Sink> sinks;
    std::istringstream in(capture_as_audio_user({"pactl", "list", "sinks"}));
    std::string line;
    while (std::getline(in, line)) {
        std::string t = trim(line);
        if (t.rfind("Sink #", 0) == 0) sinks.push_back({});
        else if (!sinks.empty() && t.rfind("Name: ", 0) == 0) sinks.back().name = t.substr(6);
        else if (!sinks.empty() && t.rfind("Description: ", 0) == 0) sinks.back().desc = t.substr(13);
    }
    return sinks;
}

static void use_sink(const std::string& name) {
    run_as_audio_user({"pactl", "set-default-sink", name});
    std::istringstream in(capture_as_audio_user({"pactl", "list", "short", "sink-inputs"}));
    std::string line;
    while (std::getline(in, line)) {
        std::string id = line.substr(0, line.find('\t'));
        if (!id.empty()) run_as_audio_user({"pactl", "move-sink-input", id, name});
    }
    request_volume_refresh();  // each output has its own volume
}

// After connecting headphones, switch to them once their sink shows up.
static std::string       pending_sink_prefix;
static Clock::time_point pending_sink_until, pending_sink_last_check;

static void want_bt_sink(const std::string& mac) {
    std::string m = mac;
    std::replace(m.begin(), m.end(), ':', '_');
    pending_sink_prefix = "bluez_output." + m;
    pending_sink_until = Clock::now() + std::chrono::seconds(12);
}

static void check_pending_sink() {
    if (pending_sink_prefix.empty() || secs_since(pending_sink_last_check) < 1.0) return;
    pending_sink_last_check = Clock::now();
    if (Clock::now() > pending_sink_until) { pending_sink_prefix.clear(); return; }
    for (auto& s : list_sinks()) {
        if (s.name.rfind(pending_sink_prefix, 0) == 0) {
            use_sink(s.name);
            toast("Output: " + s.desc);
            pending_sink_prefix.clear();
            return;
        }
    }
}

// ============================================================ bluetooth ===
struct BtDev { std::string mac, name; };

static std::vector<BtDev> parse_devices(const std::string& out) {
    std::vector<BtDev> devs;
    std::istringstream in(out);
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("Device ", 0) != 0 || line.size() < 25) continue;
        std::string mac = line.substr(7, 17);
        if (!is_mac(mac)) continue;
        devs.push_back({mac, trim(line.substr(25))});
    }
    return devs;
}

static std::vector<BtDev> bt_devices(const std::string& filter) {
    return parse_devices(run_shell("bluetoothctl devices " + filter));
}

static bool bt_is_connected(const std::string& mac) {
    return run_shell("bluetoothctl info " + mac).find("Connected: yes") != std::string::npos;
}

static bool has_bt_sink(const std::string& mac) {
    std::string prefix = "bluez_output." + mac;
    std::replace(prefix.begin(), prefix.end(), ':', '_');
    return capture_as_audio_user({"pactl", "list", "short", "sinks"}).find(prefix) != std::string::npos;
}

// Keeps the chosen headphones connected *with audio*. Earbuds often connect
// back by themselves after a reboot but only half way (no A2DP audio link),
// so "Connected: yes" is not enough: we also need their PipeWire sink.
static void bluetooth_loop() {
    int no_audio_rounds = 0;
    while (running) {
        std::string mac = get_bt_device();
        if (!job_active && !mac.empty()) {
            bool connected = bt_is_connected(mac);
            bool audio = connected && has_bt_sink(mac);
            bt_connected = audio;
            if (!connected) {
                no_audio_rounds = 0;
                run_shell("timeout 15 bluetoothctl connect " + mac);
            } else if (!audio && ++no_audio_rounds == 1) {
                // Card present but on the wrong profile ("off", headset)?
                // WirePlumber remembers profiles, so ask for A2DP explicitly.
                std::string card = "bluez_card." + mac;
                std::replace(card.begin(), card.end(), ':', '_');
                run_as_audio_user({"pactl", "set-card-profile", card, "a2dp-sink"});
            } else if (!audio && no_audio_rounds >= 3) {  // still no audio: reconnect
                no_audio_rounds = 0;
                std::cerr << "Bluetooth: " << mac << " connected without audio, reconnecting\n";
                run_shell("timeout 10 bluetoothctl disconnect " + mac);
                sleep(3);
                run_shell("timeout 15 bluetoothctl connect " + mac);
            } else if (audio) {
                no_audio_rounds = 0;
            }
        } else if (mac.empty()) {
            bt_connected = !bt_devices("Connected").empty();
        }
        for (int i = 0; i < 10 && running; i++) sleep(1);
    }
}

// ----------------------------------------------------------------- wifi ---
static bool wifi_enabled() {
    return trim(run_shell("nmcli radio wifi")) == "enabled";
}

// Long Bluetooth commands run on a worker thread; the result is handled on
// the main thread so menus and playback state stay single-threaded.
struct Job {
    std::string label, cmd, out;
    int rc = -1;
    std::atomic<bool> done{false};
    std::function<void(int, const std::string&)> on_done;
};
static std::shared_ptr<Job> job;

static void start_job(const std::string& label, const std::string& cmd,
                      std::function<void(int, const std::string&)> on_done) {
    if (job) return;
    job = std::make_shared<Job>();
    job->label = label;
    job->cmd = cmd;
    job->on_done = std::move(on_done);
    job_active = true;
    std::thread([j = job] {
        j->out = run_shell(j->cmd, &j->rc);
        j->done = true;
    }).detach();
}

static void poll_job() {
    if (!job || !job->done) return;
    auto j = job;
    job.reset();
    job_active = false;
    j->on_done(j->rc, j->out);
}

// ================================================================= menus ===
struct MenuItem {
    std::string label;
    std::function<void()> action;  // null = not selectable
};
struct Menu {
    std::string id, title;
    std::function<std::vector<MenuItem>()> build;
    std::vector<MenuItem> items;
    int sel = 0, top = 0;
};
static std::vector<Menu> menus;  // stack; empty = now-playing screen
static Clock::time_point last_input;

static void push_menu(const std::string& id, const std::string& title,
                      std::function<std::vector<MenuItem>()> build) {
    Menu m;
    m.id = id;
    m.title = title;
    m.build = std::move(build);
    m.items = m.build();
    menus.push_back(std::move(m));
}

static void rebuild_menus() {
    for (auto& m : menus) {
        m.items = m.build();
        if (m.sel >= (int)m.items.size()) m.sel = std::max(0, (int)m.items.size() - 1);
    }
}

static void pop_menu_id(const std::string& id) {
    if (!menus.empty() && menus.back().id == id) menus.pop_back();
}

// ---- Bluetooth menu ----
static std::vector<MenuItem> build_bt_menu();

static void bt_connect(const BtDev& d) {
    start_job("Connecting", "timeout 20 bluetoothctl connect " + d.mac,
              [d](int, const std::string& out) {
                  if (out.find("Connection successful") != std::string::npos) {
                      set_bt_device(d.mac);
                      want_bt_sink(d.mac);
                      toast("Connected");
                  } else {
                      toast("Connect failed");
                  }
                  rebuild_menus();
              });
}

static void bt_disconnect(const BtDev& d) {
    start_job("Disconnecting", "timeout 10 bluetoothctl disconnect " + d.mac,
              [d](int, const std::string&) {
                  if (get_bt_device() == d.mac) set_bt_device("");  // stop auto-reconnect
                  toast("Disconnected");
                  rebuild_menus();
              });
}

static void bt_forget(const BtDev& d) {
    start_job("Forgetting", "timeout 10 bluetoothctl remove " + d.mac,
              [d](int, const std::string&) {
                  if (get_bt_device() == d.mac) set_bt_device("");
                  pop_menu_id("bt-device");
                  toast("Forgotten");
                  rebuild_menus();
              });
}

static void bt_pair(const BtDev& d) {
    // "pairable on" makes BlueZ bond (store the link key); without it the
    // pairing is temporary and lost on reboot. Discovery stays on while
    // pairing so the device remains visible.
    std::string cmd =
        "bluetoothctl pairable on >/dev/null 2>&1; "
        "bluetoothctl --timeout 40 scan on >/dev/null 2>&1 & S=$!; sleep 2; "
        "timeout 25 bluetoothctl --agent NoInputNoOutput pair " + d.mac + "; "
        "timeout 5 bluetoothctl trust " + d.mac + "; "
        "timeout 20 bluetoothctl connect " + d.mac + "; "
        "kill $S 2>/dev/null; true";
    start_job("Pairing", cmd, [d](int, const std::string& out) {
        bool paired = out.find("Pairing successful") != std::string::npos ||
                      out.find("AlreadyExists") != std::string::npos;
        if (out.find("Connection successful") != std::string::npos) {
            set_bt_device(d.mac);
            want_bt_sink(d.mac);
            pop_menu_id("bt-found");
            toast("Connected");
        } else {
            toast(paired ? "Paired, not connected" : "Pairing failed", 3);
        }
        rebuild_menus();
    });
}

static void bt_scan() {
    start_job("Scanning 10s",
              "bluetoothctl --timeout 10 scan on >/dev/null 2>&1; bluetoothctl devices",
              [](int, const std::string& out) {
                  std::set<std::string> paired;
                  for (auto& d : bt_devices("Paired")) paired.insert(d.mac);
                  std::vector<BtDev> found;
                  for (auto& d : parse_devices(out)) {
                      std::string unnamed = d.mac;
                      std::replace(unnamed.begin(), unnamed.end(), ':', '-');
                      if (!paired.count(d.mac) && d.name != unnamed) found.push_back(d);
                  }
                  push_menu("bt-found", "Pair a device", [found] {
                      std::vector<MenuItem> items;
                      for (auto& d : found) items.push_back({d.name, [d] { bt_pair(d); }});
                      if (items.empty()) items.push_back({"(nothing found)", nullptr});
                      return items;
                  });
              });
}

static std::vector<MenuItem> build_bt_device_menu(const BtDev& d) {
    std::vector<MenuItem> items;
    if (bt_is_connected(d.mac)) items.push_back({"Disconnect", [d] { bt_disconnect(d); }});
    else                        items.push_back({"Connect", [d] { bt_connect(d); }});
    items.push_back({"Forget device", [d] { bt_forget(d); }});
    return items;
}

static std::vector<MenuItem> build_bt_menu() {
    std::vector<MenuItem> items;
    items.push_back({"Scan for devices", bt_scan});
    std::set<std::string> connected;
    for (auto& d : bt_devices("Connected")) connected.insert(d.mac);
    for (auto& d : bt_devices("Paired")) {
        std::string label = (connected.count(d.mac) ? "* " : "  ") + d.name;
        items.push_back({label, [d] {
            push_menu("bt-device", d.name, [d] { return build_bt_device_menu(d); });
        }});
    }
    // Wi-Fi shares the 2.4 GHz band (and an antenna next to the USB port)
    // with the Bluetooth dongle; turning it off can stop audio dropouts.
    // NetworkManager remembers the setting across reboots. Off = no SSH.
    bool wifi = wifi_enabled();
    items.push_back({std::string("Wi-Fi: ") + (wifi ? "On" : "Off"), [wifi] {
        run_shell(std::string("nmcli radio wifi ") + (wifi ? "off" : "on"));
        toast(wifi ? "Wi-Fi off (no SSH)" : "Wi-Fi on", 3);
        rebuild_menus();
    }});
    return items;
}

// ---- Audio output menu ----
static std::vector<MenuItem> build_audio_menu() {
    std::vector<MenuItem> items;
    std::string def = trim(capture_as_audio_user({"pactl", "get-default-sink"}));
    auto sinks = list_sinks();
    bool only_dummy = std::all_of(sinks.begin(), sinks.end(),
                                  [](const Sink& s) { return s.name == "auto_null"; });
    for (auto& s : sinks) {
        if (s.name == "auto_null" && !only_dummy) continue;
        std::string label = (s.name == def ? "* " : "  ") + (s.desc.empty() ? s.name : s.desc);
        items.push_back({label, [s] {
            use_sink(s.name);
            toast("Output: " + s.desc);
            rebuild_menus();
        }});
    }
    if (items.empty()) items.push_back({"(no outputs)", nullptr});
    return items;
}

// ---- Song list menu ----
static std::vector<MenuItem> build_songs_menu() {
    std::vector<MenuItem> items;
    items.push_back({std::string("Shuffle: ") + (shuffle_on ? "On" : "Off"), [] {
        toggle_shuffle();
        rebuild_menus();
    }});
    for (size_t i = 0; i < playlist.size(); i++) {
        std::string name = playlist[i].stem().string();
        std::replace(name.begin(), name.end(), '_', ' ');
        std::string label = (i == current && loaded ? "> " : "  ") + name;
        items.push_back({label, [i] {
            fail_count = 0;
            size_t p = std::find(order.begin(), order.end(), i) - order.begin();
            play_pos(p);
            menus.clear();
        }});
    }
    if (playlist.empty()) items.push_back({"(no songs in ~/Music)", nullptr});
    return items;
}

static void toggle_root_menu(const std::string& id) {
    bool was_open = !menus.empty() && menus.front().id == id;
    menus.clear();
    if (was_open) return;
    if (id == "bt") {
        push_menu("bt", "Bluetooth", build_bt_menu);
    } else if (id == "audio") {
        push_menu("audio", "Audio output", build_audio_menu);
    } else {
        push_menu("songs", "Songs (" + std::to_string(playlist.size()) + ")", build_songs_menu);
        if (!playlist.empty()) menus.back().sel = (int)current + 1;  // start at the playing song
    }
}

// ================================================================ input ===
// pigpio calls on_button on its own thread; it only queues the key. The main
// loop does the work, so all player state lives on one thread.
static std::mutex                 input_mx;
static std::deque<int>            input_q;
static std::atomic<int64_t>       down_since_ms[32];
static int64_t                    last_repeat_ms[32];

static void queue_key(int gpio) {
    std::lock_guard<std::mutex> lk(input_mx);
    input_q.push_back(gpio);
}

static void on_button(int, unsigned gpio, unsigned level, uint32_t) {
    if (gpio >= 32) return;
    if (level == 0) {
        down_since_ms[gpio] = now_ms();
        queue_key(gpio);
    } else if (level == 1) {
        down_since_ms[gpio] = 0;
    }
}

static void check_key_repeat() {
    int64_t now = now_ms();
    for (int g : REPEAT_BUTTONS) {
        int64_t d = down_since_ms[g];
        if (d && now - d > 500 && now - last_repeat_ms[g] > 200) {
            last_repeat_ms[g] = now;
            queue_key(g);
        }
    }
}

static void handle_key(int g) {
    last_input = Clock::now();
    if (job) return;  // busy with Bluetooth, ignore keys

    if (g == BTN_BT_MENU)    { toggle_root_menu("bt"); return; }
    if (g == BTN_AUDIO_MENU) { toggle_root_menu("audio"); return; }
    if (g == BTN_SONGS)      { toggle_root_menu("songs"); return; }

    if (!menus.empty()) {
        Menu& m = menus.back();
        int n = (int)m.items.size();
        if (g == BTN_UP && n)        m.sel = (m.sel + n - 1) % n;
        else if (g == BTN_DOWN && n) m.sel = (m.sel + 1) % n;
        else if (g == BTN_PREV)      menus.pop_back();
        else if ((g == BTN_PLAY || g == BTN_NEXT) && n && m.items[m.sel].action) {
            auto action = m.items[m.sel].action;  // copy: the action may change the menu stack
            action();
        }
        return;
    }

    if      (g == BTN_PLAY)    toggle_pause();
    else if (g == BTN_NEXT)    next_song();
    else if (g == BTN_PREV)    prev_song();
    else if (g == BTN_UP)      change_volume(+VOLUME_STEP_PERCENT);
    else if (g == BTN_DOWN)    change_volume(-VOLUME_STEP_PERCENT);
}

static bool handle_input() {
    std::deque<int> keys;
    {
        std::lock_guard<std::mutex> lk(input_mx);
        keys.swap(input_q);
    }
    for (int g : keys) handle_key(g);
    return !keys.empty();
}

// ============================================================== display ===
static const int W = 128;
static const int CHARS = W / 6;  // text size 1 = 6x8 px

static std::string fmt_time(double s) {
    int t = (int)s;
    char buf[8];
    snprintf(buf, sizeof buf, "%02d:%02d", (t / 60) % 100, t % 60);
    return buf;
}

static void print_at(int x, int y, const std::string& s, size_t max_chars = CHARS) {
    display.setCursor(x, y);
    display.print(s.substr(0, max_chars).c_str());
}

static void draw_title_bar(const std::string& title) {
    display.fillRect(0, 0, W, 10, WHITE);
    display.setTextColor(BLACK);
    print_at(2, 1, title, CHARS - 1);
    display.setTextColor(WHITE);
}

static void draw_now_playing() {
    if (playlist.empty()) {
        print_at(0, 16, "No music found in");
        print_at(0, 28, MUSIC_DIR);
        return;
    }

    std::string title = playlist[current].stem().string();
    std::replace(title.begin(), title.end(), '_', ' ');
    print_at(0, 0, title);
    if (title.size() > (size_t)CHARS) print_at(0, 9, title.substr(CHARS));

    double e = elapsed();
    display.drawRect(0, 22, W, 8, WHITE);
    if (duration > 0) display.fillRect(1, 23, (int)((W - 2) * (e / duration)), 6, WHITE);

    print_at(0, 34, fmt_time(e));
    if (duration > 0) {
        std::string total = fmt_time(duration);
        print_at(W - 6 * (int)total.size(), 34, total);
    }
    const int ix = 60, iy = 34;
    if (paused || !loaded) {
        display.fillTriangle(ix, iy, ix, iy + 7, ix + 6, iy + 3, WHITE);
    } else {
        display.fillRect(ix, iy, 3, 8, WHITE);
        display.fillRect(ix + 5, iy, 3, 8, WHITE);
    }

    print_at(0, 54, std::to_string(pos + 1) + "/" + std::to_string(playlist.size()));
    if (shuffle_on) print_at(52, 54, "SHUF");
    if (bt_connected) print_at(W - 12, 54, "BT");
}

static void draw_menu(Menu& m) {
    const int ROWS = 5, ROW_H = 10, Y0 = 13;
    draw_title_bar(m.title);

    int n = (int)m.items.size();
    if (m.sel < m.top) m.top = m.sel;
    if (m.sel >= m.top + ROWS) m.top = m.sel - ROWS + 1;

    for (int i = m.top; i < std::min(n, m.top + ROWS); i++) {
        int y = Y0 + (i - m.top) * ROW_H;
        if (i == m.sel) {
            display.fillRect(0, y - 1, W - 6, ROW_H, WHITE);
            display.setTextColor(BLACK);
        }
        print_at(2, y, m.items[i].label, CHARS - 1);
        display.setTextColor(WHITE);
    }
    // Scroll hints on the right edge.
    if (m.top > 0)
        display.fillTriangle(W - 3, Y0, W - 6, Y0 + 4, W, Y0 + 4, WHITE);
    if (m.top + ROWS < n)
        display.fillTriangle(W - 6, 58, W, 58, W - 3, 62, WHITE);
}

static void draw_busy() {
    static const char spin[] = "|/-\\";
    draw_title_bar("Bluetooth");
    std::string label = job->label + " " + spin[(now_ms() / 250) % 4];
    print_at((W - 6 * (int)std::min(label.size(), (size_t)CHARS)) / 2, 30, label);
}

static void draw_toast() {
    std::string t = toast_text.substr(0, CHARS - 2);
    display.fillRect(2, 22, W - 4, 20, BLACK);
    display.drawRect(2, 22, W - 4, 20, WHITE);
    print_at((W - 6 * (int)t.size()) / 2, 28, t);
}

static void draw() {
    if (!oled_ok) return;
    display.clearDisplay();
    display.setTextSize(1);
    display.setTextWrap(false);
    display.setTextColor(WHITE);

    if (job)                  draw_busy();
    else if (!menus.empty())  draw_menu(menus.back());
    else                      draw_now_playing();

    if (!toast_text.empty() && Clock::now() < toast_until) draw_toast();
    display.display();
}

// ================================================================= main ===
static void on_signal(int) { running = false; }

int main() {
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);  // writing to a dead mpg123 must not kill us

    if (!prepare_audio_user()) {
        std::cerr << "Unknown audio user " << AUDIO_USER << std::endl;
        return 1;
    }
    load_config();

    int pi = pigpio_start(nullptr, nullptr);
    if (pi < 0) {
        std::cerr << "Failed to connect to pigpiod" << std::endl;
        return 1;
    }

    if (display.init(OLED_I2C_RESET, OLED_ADAFRUIT_I2C_128x64)) {
        display.begin();
        oled_ok = true;
    } else {
        std::cerr << "OLED init failed, running without display" << std::endl;
    }

    for (int gpio : ALL_BUTTONS) {
        set_mode(pi, gpio, PI_INPUT);
        set_pull_up_down(pi, gpio, PI_PUD_UP);
        set_glitch_filter(pi, gpio, 20000);  // 20 ms debounce
        callback(pi, gpio, EITHER_EDGE, on_button);
    }

    std::thread(bluetooth_loop).detach();
    std::thread(volume_loop).detach();
    std::thread(audio_events_loop).detach();

    scan_music();
    if (playlist.empty()) std::cerr << "No MP3 files in " << MUSIC_DIR << std::endl;
    else play_pos(0);

    auto last_draw = Clock::now() - std::chrono::seconds(1);
    auto last_scan = Clock::now();
    while (running) {
        bool input = handle_input();
        check_key_repeat();
        poll_job();
        poll_player();
        check_pending_sink();

        if (retry_pending && Clock::now() >= retry_at) play_pos(pos);

        if (playlist.empty() && secs_since(last_scan) > 5) {  // wait for music to appear
            last_scan = Clock::now();
            scan_music();
            if (!playlist.empty()) play_pos(0);
        }

        if (!menus.empty() && !job && secs_since(last_input) > MENU_TIMEOUT_SECS) menus.clear();

        if (input || secs_since(last_draw) >= 0.2) {
            last_draw = Clock::now();
            draw();
        }
        usleep(20000);
    }

    stop_mpg123();
    if (oled_ok) {
        display.clearDisplay();
        display.display();
    }
    pigpio_stop(pi);
    std::cout << "Exiting" << std::endl;
    return 0;
}
