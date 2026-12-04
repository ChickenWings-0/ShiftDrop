// How the Linux FfmpegEngine (src/platform/linux/Ffmpeg.cpp) runs its child, with shell scripts in
// ffmpeg's place: what it is given, what it gives back, and that it is never left running. The media
// tests run the real ffmpeg when SHIFTDROP_FFMPEG points at one.
#include "Ffmpeg.h"
#include "TestUtil.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

using namespace sd;
using namespace sd::test;

namespace
{
    // An executable script standing in for ffmpeg.
    std::wstring Script(const TempDir& dir, const std::wstring& name, const std::string& body)
    {
        const auto path = dir / name;
        WriteText(path, "#!/bin/sh\n" + body);
        chmod(Narrow(path).c_str(), 0755);
        return path;
    }

    // Is `pid` still running? A killed process can stay a zombie until something reaps it, and in a
    // container whose first process doesn't reap orphans it stays one: that counts as gone.
    bool Running(pid_t pid)
    {
        const std::string stat = ReadAll(Widen("/proc/" + std::to_string(pid) + "/stat"));
        const auto close = stat.rfind(')');   // the name, in parentheses, may hold spaces
        if (close == std::string::npos || close + 2 >= stat.size())
            return false;
        const char state = stat[close + 2];
        return state != 'Z' && state != 'X';
    }
}

TEST(LinuxFfmpeg, ProgressAndLogComeFromThePipes)
{
    TempDir dir;
    // The input's duration in the log (stderr), then progress (stdout), as ffmpeg -progress pipe:1
    // writes it. Real ffmpeg reads the input before it writes anything, so the duration comes first.
    const FfmpegEngine engine(Script(dir, L"ffmpeg", R"(echo "  Duration: 00:00:10.00, start: 0.000000, bitrate: 1 kb/s" >&2
sleep 0.3
echo "out_time_us=2500000"
echo "out_time_us=5000000"
echo "args: $*" >&2
exit 0
)"));
    std::vector<double> seen;
    std::vector<std::string> log;
    std::stop_source never;
    const auto r = engine.Run({ L"-i", L"in put.mp4", L"caf\u00e9.mkv" }, [&](double p) { seen.push_back(p); }, never.get_token(), &log);
    EXPECT_TRUE(r.ok) << Narrow(r.error);
    EXPECT_EQ(seen, (std::vector<double>{ 0.25, 0.5 }));
    ASSERT_EQ(log.size(), 2u);
    EXPECT_EQ(log[1], "args: -i in put.mp4 caf\xC3\xA9.mkv");   // each argument whole, in UTF-8, no shell between

    // An output of known length (a trim, a join): progress against that, whatever the log says.
    seen.clear();
    EXPECT_TRUE(engine.Run({}, [&](double p) { seen.push_back(p); }, never.get_token(), nullptr, 20'000'000).ok);
    EXPECT_EQ(seen, (std::vector<double>{ 0.125, 0.25 }));
}

TEST(LinuxFfmpeg, AFailureSaysWhatFfmpegSaid)
{
    TempDir dir;
    const FfmpegEngine engine(Script(dir, L"ffmpeg", R"(for n in 1 2 3 4; do echo "line $n" >&2; done
echo "Conversion failed!" >&2
exit 1
)"));
    std::stop_source never;
    const auto r = engine.Run({}, nullptr, never.get_token());
    EXPECT_FALSE(r.ok);
    EXPECT_FALSE(r.cancelled);
    EXPECT_EQ(r.error, L"line 3 | line 4 | Conversion failed!");

    const FfmpegEngine silent(Script(dir, L"quiet", "exit 3\n"));
    EXPECT_EQ(silent.Run({}, nullptr, never.get_token()).error, L"ffmpeg exited with code 3");
}

TEST(LinuxFfmpeg, CancellingKillsItAndWhatItStarted)
{
    TempDir dir;
    const auto pids = Narrow(dir / L"pids");
    // ffmpeg's stand-in starts a child of its own, then both wait far longer than the test.
    const FfmpegEngine engine(Script(dir, L"ffmpeg", "sleep 60 & echo $$ $! > '" + pids + "'\nwait\n"));
    std::stop_source stop;
    std::jthread canceller([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        stop.request_stop();
    });
    const auto started = std::chrono::steady_clock::now();
    const auto r = engine.Run({}, nullptr, stop.get_token());
    EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(5));
    EXPECT_TRUE(r.cancelled);
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(r.error, L"cancelled");
    pid_t shell = 0, sleeper = 0;
    ASSERT_EQ(std::sscanf(ReadAll(dir / L"pids").c_str(), "%d %d", &shell, &sleeper), 2);
    EXPECT_FALSE(Running(shell));
    for (int i = 0; i < 50 && Running(sleeper); ++i)   // its child is killed with the group, then reaped by init
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_FALSE(Running(sleeper));
}

TEST(LinuxFfmpeg, ItGetsNoInputAndNoOpenFilesOfOurs)
{
    TempDir dir;
    // A file of ours, open while ffmpeg runs: it must not see it.
    const int ours = open(Narrow(dir / L"ours").c_str(), O_WRONLY | O_CREAT, 0600);   // no O_CLOEXEC, on purpose
    ASSERT_GE(ours, 0);
    const FfmpegEngine engine(Script(dir, L"ffmpeg", R"(read line && echo "read: $line" >&2
ls /proc/$$/fd >&2
)"));
    std::vector<std::string> log;
    std::stop_source never;
    const auto r = engine.Run({}, nullptr, never.get_token(), &log);
    close(ours);
    EXPECT_TRUE(r.ok) << Narrow(r.error);
    for (const auto& line : log)
        EXPECT_FALSE(line.starts_with("read:")) << line;   // stdin is /dev/null: nothing to read
    std::vector<std::string> fds(log.begin(), log.end());
    std::erase_if(fds, [](const std::string& s) { return s.starts_with("read"); });
    // 0, 1, 2, and the one sh opens to list the folder at most.
    EXPECT_LE(fds.size(), 4u);
    EXPECT_EQ(std::find(fds.begin(), fds.end(), std::to_string(ours)), fds.end());
}

TEST(LinuxFfmpeg, AMissingProgramIsAnError)
{
    TempDir dir;
    std::stop_source never;
    const FfmpegEngine none(L"");
    EXPECT_FALSE(none.Available());
    EXPECT_FALSE(none.Run({}, nullptr, never.get_token()).error.empty());

    const FfmpegEngine gone(dir / L"no-such-ffmpeg");
    const auto r = gone.Run({}, nullptr, never.get_token());
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(r.error, L"cannot start ffmpeg: No such file or directory");

    WriteText(dir / L"not-executable", "#!/bin/sh\n");
    const FfmpegEngine plain(dir / L"not-executable");
    EXPECT_EQ(plain.Run({}, nullptr, never.get_token()).error, L"cannot start ffmpeg: Permission denied");
}

TEST(LinuxFfmpeg, LocateFindsTheEngineByVariableOrNextToUs)
{
    TempDir dir;
    const char* set = std::getenv("SHIFTDROP_FFMPEG");
    const std::string before = set ? set : "";
    const auto fake = Script(dir, L"ffmpeg", "exit 0\n");
    setenv("SHIFTDROP_FFMPEG", Narrow(fake).c_str(), 1);
    EXPECT_EQ(FfmpegEngine::Locate(), fake);
    setenv("SHIFTDROP_FFMPEG", Narrow(dir / L"gone").c_str(), 1);
    EXPECT_EQ(FfmpegEngine::Locate(), L"");   // a path that isn't there is not used
    if (set)
        setenv("SHIFTDROP_FFMPEG", before.c_str(), 1);
    else
        unsetenv("SHIFTDROP_FFMPEG");
}

TEST(LinuxFfmpeg, TheRealFfmpegMakesProbesAndConverts)
{
    const auto engine = TestFfmpeg();
    if (!engine->Available())
        GTEST_SKIP() << "SHIFTDROP_FFMPEG is not set";
    TempDir dir;
    // The same test clip as on Windows (MediaTests.cpp): two seconds of picture and tone.
    const auto clip = dir / L"my clip.avi";
    std::stop_source never;
    const auto made = engine->Run({ L"-hide_banner", L"-nostdin", L"-f", L"lavfi", L"-i", L"testsrc=s=321x241:r=25:d=2", L"-f", L"lavfi", L"-i",
                                    L"sine=f=440:d=2", L"-c:v", L"mpeg4", L"-c:a", L"pcm_s16le", L"-shortest", L"-y", L"-f", L"avi", clip },
                                  nullptr, never.get_token());
    ASSERT_TRUE(made.ok) << Narrow(made.error);

    const auto info = engine->Probe(clip);
    EXPECT_NEAR(static_cast<double>(info.durationUs), 2e6, 1e5);
    EXPECT_EQ(info.videoCodec, "mpeg4");
    EXPECT_EQ(info.audioCodec, "pcm_s16le");
    EXPECT_EQ(info.width, 321);
    EXPECT_EQ(info.height, 241);

    // Progress comes from -progress pipe:1 as the output grows, and ends near the whole.
    double last = 0;
    const auto converted = engine->Run({ L"-hide_banner", L"-nostdin", L"-i", clip, L"-c:v", L"mpeg4", L"-c:a", L"pcm_s16le", L"-progress", L"pipe:1",
                                         L"-y", dir / L"out.avi" },
                                       [&](double p) { last = std::max(last, p); }, never.get_token());
    ASSERT_TRUE(converted.ok) << Narrow(converted.error);
    EXPECT_GT(last, 0.9);
    EXPECT_GT(FileSize(dir / L"out.avi"), 0u);
}
