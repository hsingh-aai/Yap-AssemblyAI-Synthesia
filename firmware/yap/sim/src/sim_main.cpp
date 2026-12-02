// Yap watch simulator: runs the firmware's real app_main() (firmware/yap/main/main.c) and UI code on the Mac.
//
//   yap_sim                      window: the carousel, driven by the keyboard and mouse
//   yap_sim --headless           every scenario in sim/scenarios/, each in a fresh simulator; PNGs in sim/out/
//   yap_sim --headless --scenario sim/scenarios/blurt.txt     just that one
//
// Window options (the watch's provisioning): --no-wifi --bad-wifi --no-room --no-passes --no-key

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <vector>

#include "esp_timer.h"
#include "input.h"
#include "nvs.h"

#include "lgfx/v1/panel/Panel_CO5300.hpp"
#include "script.h"
#include "sim.h"

#include <mach-o/dyld.h>

extern "C" void app_main(void);
extern char **environ;

sim_knobs_t sim_knobs = { SIM_OK, SIM_OK, SIM_OK, SIM_OK, false, NULL, -1.0f };
const char *sim_assets_dir = SIM_ASSETS_DIR;

extern "C" bool sim_should_fail(sim_outcome_t knob)
{
    if (knob == SIM_FAIL) return true;
    if (sim_knobs.fail_next) {
        sim_knobs.fail_next = false;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------------------------------------------
// Provisioning: what tools/yap_provision.py would have written to the watch's NVS (no real secrets anywhere)
// ---------------------------------------------------------------------------------------------------------------
struct boot_opts {
    bool no_wifi = false, bad_wifi = false, no_room = false, no_passes = false, no_key = false;
};

static bool boot_opt(boot_opts &b, const std::string &o)
{
    if (o == "no-wifi") b.no_wifi = true;
    else if (o == "bad-wifi") b.bad_wifi = true;
    else if (o == "no-room") b.no_room = true;
    else if (o == "no-passes") b.no_passes = true;
    else if (o == "no-key") b.no_key = true;
    else return false;
    return true;
}

static void provision(const boot_opts &b)
{
    nvs_handle_t h;
    nvs_open("watch", NVS_READWRITE, &h);
    if (!b.no_wifi) {
        nvs_set_str(h, "ssid", "Yap Demo");
        nvs_set_str(h, "pass", b.bad_wifi ? "not-the-password" : "yapyapyap");
    }
    if (!b.no_room) {
        nvs_set_str(h, "url", "wss://yap-sim.livekit.invalid");
        uint32_t n = b.no_passes ? 0 : 20;
        nvs_set_u32(h, "tok_n", n);
        nvs_set_u32(h, "tok_next", 0);
        for (uint32_t i = 0; i < n; i++) {
            char key[16], val[32];
            snprintf(key, sizeof key, "tok%u", (unsigned)i);
            snprintf(val, sizeof val, "sim-room-pass-%u", (unsigned)i);
            nvs_set_str(h, key, val);
        }
    }
    nvs_set_u32(h, "av_ms", 170);
    nvs_close(h);
    if (!b.no_key) {
        nvs_open("aai", NVS_READWRITE, &h);
        nvs_set_str(h, "key", "sim-placeholder-not-a-key");
        nvs_close(h);
    }
}

static pthread_t app_thread;
static void *app_main_thread(void *) { app_main(); return nullptr; }

static void start_firmware(void)
{
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1 << 20);
    pthread_create(&app_thread, &attr, app_main_thread, nullptr);
    pthread_attr_destroy(&attr);
}

// ---------------------------------------------------------------------------------------------------------------
// Window
// ---------------------------------------------------------------------------------------------------------------
static void *input_thread(void *) { sim_input_poll_sdl(); return nullptr; }

// --selftest: press keys through SDL's own event queue (the path a real key press takes: SDL event -> Panel_sdl's key
// map -> emulated GPIO -> sim_input), save the screen, quit. Checks the window's key map without macOS permissions.
static void push_key(SDL_Keycode k, bool down)
{
    SDL_Event e = {};
    e.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    e.key.state = down ? SDL_PRESSED : SDL_RELEASED;
    e.key.keysym.sym = k;
    SDL_PushEvent(&e);
}

static void press(SDL_Keycode k)
{
    push_key(k, true);
    usleep(120000);
    push_key(k, false);
    usleep(600000);
}

static void *selftest_thread(void *)
{
    usleep(3500000);  // boot
    press(SDLK_b);      // Notetaker
    press(SDLK_TAB);    // Avatar
    press(SDLK_h);      // home: Blurt
    press(SDLK_SPACE);  // start listening
    usleep(2500000);
    std::string png = std::string(SIM_OUT_DIR) + "/window_selftest.png";
    bool ok = sim_screen_png(png.c_str());
    fprintf(stderr, "selftest: wrote %s%s\n", png.c_str(), ok ? "" : " FAILED");
    _exit(ok ? 0 : 1);
}

static int run_window(const boot_opts &b, bool selftest)
{
    mkdir(SIM_OUT_DIR, 0755);
    printf("Yap watch simulator\n"
           "  A or space   yellow button (\"do it\"); hold it for push-to-talk in Avatar\n"
           "  B or tab     blue button (next mode)\n"
           "  H            yellow + blue together (home)\n"
           "  mouse click  tap the screen\n"
           "  F            make the next service fail (STT, LLM, avatar room or Wi-Fi join)\n"
           "  S            screenshot to %s\n"
           "  P            power button double-click\n"
           "  close the window to quit\n", SIM_OUT_DIR);
    using lgfx::Panel_sdl;
    if (Panel_sdl::setup() != 0) return 1;  // SDL lives on the main thread (macOS insists)
    Panel_sdl::addKeyCodeMapping(SDLK_a, 2);
    Panel_sdl::addKeyCodeMapping(SDLK_SPACE, 2);
    Panel_sdl::addKeyCodeMapping(SDLK_b, 1);
    Panel_sdl::addKeyCodeMapping(SDLK_TAB, 1);
    Panel_sdl::addKeyCodeMapping(SDLK_h, 3);
    Panel_sdl::addKeyCodeMapping(SDLK_s, 4);
    Panel_sdl::addKeyCodeMapping(SDLK_f, 5);
    Panel_sdl::addKeyCodeMapping(SDLK_p, 6);
    provision(b);
    pthread_t th;
    pthread_create(&th, nullptr, input_thread, nullptr);
    start_firmware();
    if (selftest) pthread_create(&th, nullptr, selftest_thread, nullptr);
    while (Panel_sdl::loop() == 0) {}
    _exit(0);  // the firmware's tasks never end; don't run static destructors under them
}

// ---------------------------------------------------------------------------------------------------------------
// Headless: one scenario
// ---------------------------------------------------------------------------------------------------------------
static std::string out_dir = SIM_OUT_DIR;

struct step {
    int line;
    std::vector<std::string> w;
};

static std::vector<std::string> words(const std::string &s)
{
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) i++;
        if (i >= s.size() || s[i] == '#') break;
        size_t j = i;
        while (j < s.size() && s[j] != ' ' && s[j] != '\t') j++;
        out.push_back(s.substr(i, j - i));
        i = j;
    }
    return out;
}

static void msleep(int ms) { usleep((useconds_t)ms * 1000); }

static void click(int down, int up)
{
    sim_input_post(down, 0, 0);
    msleep(60);
    sim_input_post(up, 0, 0);
}

static sim_outcome_t outcome(const std::string &s, bool *ok)
{
    *ok = true;
    if (s == "ok") return SIM_OK;
    if (s == "fail") return SIM_FAIL;
    if (s == "silent") return SIM_SILENT;
    *ok = false;
    return SIM_OK;
}

// A screen that is all one colour inside the glass is almost certainly broken (nothing drawn).
static int distinct_pixels(const std::vector<uint8_t> &rgb)
{
    const uint8_t *bg = &rgb[(234 * 468 + 234) * 3];
    int n = 0;
    for (size_t i = 0; i < rgb.size(); i += 3)
        if (rgb[i] != bg[0] || rgb[i + 1] != bg[1] || rgb[i + 2] != bg[2]) n++;
    return n;
}

static std::string read_log(const std::string &path)
{
    fflush(stdout);
    std::string all;
    if (FILE *lf = fopen(path.c_str(), "r")) {
        char b[4096];
        size_t n;
        while ((n = fread(b, 1, sizeof b, lf)) > 0) all.append(b, n);
        fclose(lf);
    }
    return all;
}

static int run_scenario(const std::string &path)
{
    std::string name = path.substr(path.find_last_of('/') + 1);
    if (name.size() > 4 && name.substr(name.size() - 4) == ".txt") name.resize(name.size() - 4);
    mkdir(out_dir.c_str(), 0755);
    std::string log = out_dir + "/" + name + ".log";
    // The firmware's printf lines ("[say] ...") and its ESP_LOG lines share the log file; this process reports on stderr.
    if (!freopen(log.c_str(), "w", stdout)) return 2;
    setvbuf(stdout, nullptr, _IOLBF, 0);
    sim_log_to("-");

    FILE *f = fopen(path.c_str(), "r");
    if (!f) { fprintf(stderr, "%s: can't open\n", path.c_str()); return 2; }
    std::vector<step> steps;
    char buf[512];
    int ln = 0;
    boot_opts b;
    bool has_ready = false, bad = false;
    while (fgets(buf, sizeof buf, f)) {
        ln++;
        std::string s(buf);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        auto w = words(s);
        if (w.empty()) continue;
        if (w[0] == "options") {
            for (size_t i = 1; i < w.size(); i++)
                if (!boot_opt(b, w[i])) { fprintf(stderr, "%s:%d: unknown option '%s'\n", path.c_str(), ln, w[i].c_str()); bad = true; }
            continue;
        }
        if (w[0] == "ready") has_ready = true;
        steps.push_back({ ln, w });
    }
    fclose(f);
    if (!has_ready) steps.insert(steps.begin(), step{ 0, { "ready" } });
    if (bad) return 2;

    sim_knobs.mic_level = 0.55f;  // a steady meter, so the PNGs don't change from run to run
    provision(b);
    start_firmware();

    int shots = 0, failures = 0;
    size_t log_mark = 0;  // "until" only looks at log lines after this point
    std::vector<uint8_t> prev;
    for (const step &st : steps) {
        const auto &w = st.w;
        const std::string &c = w[0];
        auto arg = [&](size_t i) { return i < w.size() ? w[i] : std::string(); };
        auto fail = [&](const char *why) {
            fprintf(stderr, "  %s:%d: %s: %s\n", name.c_str(), st.line, c.c_str(), why);
            failures++;
        };
        bool ok = true;
        if (c == "a" || c == "b" || c == "home" || c == "tap" || c == "hold" || c == "release" || c == "power")
            log_mark = read_log(log).size();
        if (c == "ready") {
            pthread_join(app_thread, nullptr);  // app_main() returns once the carousel task is running
            msleep(400);
        } else if (c == "wait") {
            msleep(atoi(arg(1).c_str()));
        } else if (c == "a") {
            click(IN_A_DOWN, IN_A_UP);
        } else if (c == "b") {
            click(IN_B_DOWN, IN_B_UP);
        } else if (c == "home") {
            sim_input_post(IN_A_DOWN, 0, 0);
            sim_input_post(IN_B_DOWN, 0, 0);
            msleep(60);
            sim_input_post(IN_A_UP, 0, 0);
            sim_input_post(IN_B_UP, 0, 0);
        } else if (c == "hold" || c == "release") {
            bool down = c == "hold";
            if (arg(1) == "a") sim_input_post(down ? IN_A_DOWN : IN_A_UP, 0, 0);
            else if (arg(1) == "b") sim_input_post(down ? IN_B_DOWN : IN_B_UP, 0, 0);
            else fail("expected a or b");
        } else if (c == "tap") {
            if (w.size() < 3) fail("expected: tap X Y");
            else sim_input_post(IN_TAP, atoi(w[1].c_str()), atoi(w[2].c_str()));
        } else if (c == "power") {
            sim_input_post(IN_POWER_OFF, 0, 0);
        } else if (c == "stt") {
            sim_outcome_t o = outcome(arg(1), &ok);
            if (ok) { sim_knobs.stt = o; sim_knobs.stt_script = NULL; }
            else if (sim_transcript_find(arg(1).c_str())) { sim_knobs.stt = SIM_OK; sim_knobs.stt_script = strdup(arg(1).c_str()); }
            else fail("expected ok, fail, silent or a transcript name from sim/src/script.cpp");
        } else if (c == "llm" || c == "room" || c == "wifi") {
            sim_outcome_t o = outcome(arg(1), &ok);
            if (!ok || o == SIM_SILENT) fail("expected ok or fail");
            else (c == "llm" ? sim_knobs.llm : c == "room" ? sim_knobs.room : sim_knobs.wifi) = o;
        } else if (c == "agent") {
            if (arg(1) == "leave") sim_agent_leave();
            else fail("expected: agent leave");
        } else if (c == "shot") {
            if (arg(1).empty()) { fail("expected: shot NAME"); continue; }
            std::vector<uint8_t> rgb(468 * 468 * 3);
            sim_screen_rgb(rgb.data());
            std::string png = out_dir + "/" + arg(1) + ".png";
            if (!sim_screen_png(png.c_str())) fail("couldn't write the PNG");
            else if (distinct_pixels(rgb) < 200) fail("the screen is blank");
            else if (rgb == prev) fprintf(stderr, "  %s:%d: note: %s looks the same as the shot before it\n", name.c_str(), st.line, arg(1).c_str());
            prev = rgb;
            shots++;
        } else if (c == "until") {  // wait (up to 15 s) for a log line containing the text, newer than the last match
            std::string want;
            for (size_t i = 1; i < w.size(); i++) want += (i > 1 ? " " : "") + w[i];
            bool found = false;
            for (int i = 0; i < 1500 && !found; i++) {
                std::string all = read_log(log);
                size_t at = all.find(want, log_mark);
                if (at != std::string::npos) { found = true; log_mark = at + want.size(); }
                else msleep(10);
            }
            if (!found) fail(("timed out waiting for: " + want).c_str());
        } else if (c == "expect-log") {
            std::string want;
            for (size_t i = 1; i < w.size(); i++) want += (i > 1 ? " " : "") + w[i];
            if (read_log(log).find(want) == std::string::npos) fail(("not in the log: " + want).c_str());
        } else {
            fail("unknown command");
        }
        if (c == "a" || c == "b" || c == "home" || c == "tap" || c == "release" || c == "hold" || c == "power") msleep(150);
    }
    fprintf(stderr, "%-10s %2d shots  %s%s\n", name.c_str(), shots, failures ? "FAILED" : "ok",
            sim_log_errors ? "  (ESP_LOGE lines in the log)" : "");
    fflush(stdout);
    _exit(failures ? 1 : 0);
}

// ---------------------------------------------------------------------------------------------------------------
// Headless: every scenario, each in its own process (a fresh boot, like power-cycling the watch)
// ---------------------------------------------------------------------------------------------------------------
static int run_all(const char *self, const std::string &dir)
{
    std::vector<std::string> files;
    if (DIR *d = opendir(dir.c_str())) {
        while (dirent *e = readdir(d)) {
            std::string n = e->d_name;
            if (n.size() > 4 && n.substr(n.size() - 4) == ".txt") files.push_back(dir + "/" + n);
        }
        closedir(d);
    }
    std::sort(files.begin(), files.end());
    if (files.empty()) { fprintf(stderr, "no scenarios in %s\n", dir.c_str()); return 2; }
    mkdir(out_dir.c_str(), 0755);
    if (DIR *d = opendir(out_dir.c_str())) {  // last run's pictures and logs (only those: shot_*.png from the window stay)
        while (dirent *e = readdir(d)) {
            std::string n = e->d_name;
            bool old = (n.size() > 4 && (n.substr(n.size() - 4) == ".png" || n.substr(n.size() - 4) == ".log")) && n.compare(0, 5, "shot_") != 0;
            if (old) unlink((out_dir + "/" + n).c_str());
        }
        closedir(d);
    }
    fprintf(stderr, "Running %u scenarios, PNGs and logs in %s\n", (unsigned)files.size(), out_dir.c_str());
    // Several at once (each is mostly waiting on the clock); each one's report goes to a file, printed in order.
    struct child { std::string file, report; pid_t pid = 0; int status = 0; bool done = false; int64_t t0 = 0; };
    std::vector<child> kids(files.size());
    const int PARALLEL = 6;
    size_t next = 0;
    int running = 0, failed = 0;
    for (size_t i = 0; i < files.size(); i++) {
        kids[i].file = files[i];
        std::string n = files[i].substr(files[i].find_last_of('/') + 1);
        kids[i].report = out_dir + "/" + n.substr(0, n.size() - 4) + ".report";
    }
    while (next < kids.size() || running > 0) {
        while (running < PARALLEL && next < kids.size()) {
            child &k = kids[next++];
            std::vector<std::string> args = { self, "--headless", "--scenario", k.file, "--out", out_dir, "--assets", sim_assets_dir };
            std::vector<char *> argv;
            for (auto &a : args) argv.push_back((char *)a.c_str());
            argv.push_back(nullptr);
            posix_spawn_file_actions_t fa;
            posix_spawn_file_actions_init(&fa);
            posix_spawn_file_actions_addopen(&fa, 2, k.report.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            int err = posix_spawn(&k.pid, self, &fa, nullptr, argv.data(), environ);
            posix_spawn_file_actions_destroy(&fa);
            if (err != 0) { fprintf(stderr, "posix_spawn: %s\n", strerror(err)); return 2; }
            k.t0 = esp_timer_get_time();
            running++;
        }
        msleep(50);
        for (auto &k : kids) {
            if (!k.pid || k.done) continue;
            if (waitpid(k.pid, &k.status, WNOHANG) == k.pid) { k.done = true; running--; continue; }
            if (esp_timer_get_time() - k.t0 > 180 * 1000000LL) {  // 3 minutes is far more than any scenario needs
                kill(k.pid, SIGKILL);
                waitpid(k.pid, &k.status, 0);
                k.done = true;
                running--;
                if (FILE *r = fopen(k.report.c_str(), "a")) { fprintf(r, "  %s: timed out\n", k.file.c_str()); fclose(r); }
            }
        }
    }
    for (auto &k : kids) {
        if (FILE *r = fopen(k.report.c_str(), "r")) {
            char line[512];
            while (fgets(line, sizeof line, r)) fputs(line, stderr);
            fclose(r);
        }
        unlink(k.report.c_str());
        if (WIFSIGNALED(k.status)) fprintf(stderr, "  %s: CRASHED (signal %d), see its .log\n", k.file.c_str(), WTERMSIG(k.status));
        if (!WIFEXITED(k.status) || WEXITSTATUS(k.status) != 0) failed++;
    }
    fprintf(stderr, failed ? "%d of %u scenarios FAILED\n" : "All %u scenarios passed\n", failed ? failed : (int)files.size(),
            (unsigned)files.size());
    return failed ? 1 : 0;
}

int main(int argc, char **argv)
{
    bool headless = false, selftest = false;
    std::string scenario, scen_dir = SIM_SCENARIO_DIR;
    boot_opts b;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--headless") headless = true;
        else if (a == "--scenario") scenario = next();
        else if (a == "--selftest") selftest = true;
        else if (a == "--scenarios") scen_dir = next();
        else if (a == "--out") out_dir = next();
        else if (a == "--assets") sim_assets_dir = strdup(next().c_str());
        else if (a.compare(0, 2, "--") == 0 && boot_opt(b, a.substr(2))) {}
        else {
            fprintf(stderr, "usage: %s [--no-wifi|--bad-wifi|--no-room|--no-passes|--no-key]\n"
                            "       %s --headless [--scenario FILE | --scenarios DIR] [--out DIR]\n", argv[0], argv[0]);
            return 2;
        }
    }
    if (!headless) return run_window(b, selftest);
    signal(SIGPIPE, SIG_IGN);
    if (!scenario.empty()) return run_scenario(scenario);
    char self[4096];
    uint32_t len = sizeof self;
    if (_NSGetExecutablePath(self, &len) != 0) strlcpy(self, argv[0], sizeof self);
    return run_all(self, scen_dir);
}
