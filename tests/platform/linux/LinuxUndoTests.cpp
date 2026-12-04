// Undo on Linux (src/Undo.cpp, with platform/linux/RecycleBin.cpp): outputs go to the freedesktop.org
// Trash, moved and renamed items go back, and nothing is ever replaced. The tests that use the Trash
// run in a fresh child process with HOME and XDG_DATA_HOME in a throwaway folder (GIO reads them once
// per process), so they never touch the real Trash.
#include "FileIo.h"
#include "PathUtil.h"
#include "StagedOutput.h"
#include "TestUtil.h"
#include "Undo.h"
#include "platform/RecycleBin.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

using namespace sd;
using namespace sd::test;

namespace
{
    struct Fixture
    {
        TempDir dir;
        Recipes recipes{ dir };
        std::unique_ptr<HistoryStore> history = OpenStore(dir);

        // A finished conversion of `source` with one output, as an engine records it.
        RunRecord Convert(const std::wstring& source, const std::string& bytes = "pixels")
        {
            const auto& recipe = recipes.Get("to-png");
            const auto runId = history->BeginRun(recipe, 1);
            {
                StagedOutput out(history.get(), runId, source);
                EXPECT_TRUE(out.Ready()) << Narrow(out.Error());
                EXPECT_TRUE(WriteFileBytes(out.Path(), std::string_view(bytes), WriteMode::Existing));
                EXPECT_TRUE(out.Commit(L"converted", L".png").ok);
            }
            history->FinishRun(runId);
            return history->RecentRuns(1).at(0);
        }

        // A finished Move (or Rename) run that took `from` to `to`, recorded as FileMove records one.
        RunRecord Moved(const char* recipeId, const std::wstring& from, const std::wstring& to)
        {
            const auto runId = history->BeginRun(recipes.Get(recipeId), 1);
            const auto item = history->BeginItem(runId, from, L"");
            history->FinishItem(item, status::Done, to, 0, "", L"", 1);
            history->FinishRun(runId);
            return history->RecentRuns(1).at(0);
        }
    };

    // Runs `test` in a new process (gtest's threadsafe death-test style starts this program again) in
    // which HOME and XDG_DATA_HOME are a fresh folder. `test` returns what went wrong, or nothing.
    template <class Test>
    void WithOwnTrash(Test test)
    {
        GTEST_FLAG_SET(death_test_style, "threadsafe");
        EXPECT_EXIT(
            {
                std::string failure;
                {
                    TempDir home;
                    setenv("HOME", home.path().c_str(), 1);
                    setenv("XDG_DATA_HOME", (home.path() / "data").c_str(), 1);
                    failure = test(home);
                }
                std::fputs(failure.c_str(), stderr);
                std::exit(failure.empty() ? 0 : 1);
            },
            ::testing::ExitedWithCode(0), "");
    }
}

TEST(LinuxUndo, OutputsGoToTheTrash)
{
    WithOwnTrash([](const TempDir& home) -> std::string {
        Fixture f;
        // The source and its output in the throwaway home, so GIO uses the home Trash there.
        const auto folder = (home.path() / "photos").wstring();
        std::filesystem::create_directory(folder);
        const auto source = folder + L"/photo.jpg";
        WriteText(source, "jpeg");
        const auto run = f.Convert(source);
        const auto output = folder + L"/photo (converted).png";
        if (!PathExists(output))
            return "the output was not made";

        const auto report = UndoRun(*f.history, run, nullptr);
        if (!report.ok || report.recycled != 1)
            return "undo failed: " + Narrow(report.message);
        if (report.message != L"Moved 1 file(s) to the Trash.")
            return "message: " + Narrow(report.message);
        if (PathExists(output) || !PathExists(source))
            return "the output is still there, or the source went";
        const auto trash = home.path() / "data" / "Trash";
        if (ReadAll((trash / "files" / "photo (converted).png").wstring()) != "pixels")
            return "the output is not in the Trash";
        // The .trashinfo says where it came from, so Files can put it back.
        const auto info = ReadAll((trash / "info" / "photo (converted).png.trashinfo").wstring());
        if (info.find("Path=") == std::string::npos || info.find("photo%20%28converted%29.png") == std::string::npos)
            return "no restore path in the .trashinfo: " + info;
        if (f.history->Items(run.id).at(0).status != status::Undone)
            return "the item is not marked undone";
        return {};
    });
}

TEST(LinuxUndo, AnOutputChangedSinceIsNotTouched)
{
    Fixture f;
    const auto source = f.dir / L"photo.jpg";
    WriteText(source, "jpeg");
    const auto run = f.Convert(source);
    const auto output = f.dir / L"photo (converted).png";
    WriteText(output, "edited by hand");
    const auto report = UndoRun(*f.history, run, nullptr);
    EXPECT_FALSE(report.ok);
    ASSERT_EQ(report.modified.size(), 1u);
    EXPECT_EQ(ReadAll(output), "edited by hand");
}

TEST(LinuxUndo, MovesAndRenamesGoBack)
{
    Fixture f;
    // A move into another folder, whose original folder has been deleted since.
    const auto original = (f.dir.path() / "inbox" / "report.pdf").wstring();
    const auto moved = f.dir / L"report.pdf";
    WriteText(moved, "report");
    const auto move = f.Moved("move", original, moved);
    auto report = UndoRun(*f.history, move, nullptr);
    ASSERT_TRUE(report.ok) << Narrow(report.message);
    EXPECT_EQ(report.movedBack, 1);
    EXPECT_EQ(ReadAll(original), "report");
    EXPECT_FALSE(PathExists(moved));

    // A rename in place.
    const auto renamed = f.dir / L"2026 report.pdf";
    const auto old = f.dir / L"report draft.pdf";
    WriteText(renamed, "draft");
    report = UndoRun(*f.history, f.Moved("rename", old, renamed), nullptr);
    ASSERT_TRUE(report.ok) << Narrow(report.message);
    EXPECT_EQ(ReadAll(old), "draft");
    EXPECT_FALSE(PathExists(renamed));
}

TEST(LinuxUndo, PuttingBackNeverReplacesAnything)
{
    Fixture f;
    const auto original = f.dir / L"a.txt";
    const auto moved = (f.dir.path() / "b.txt").wstring();
    WriteText(moved, "moved");
    WriteText(original, "new file in the old place");
    const auto report = UndoRun(*f.history, f.Moved("move", original, moved), nullptr);
    EXPECT_FALSE(report.ok);
    EXPECT_EQ(report.occupied.size(), 1u);
    EXPECT_EQ(ReadAll(original), "new file in the old place");
    EXPECT_EQ(ReadAll(moved), "moved");

    // Taken between the check and the move: the seam itself refuses.
    std::filesystem::remove(std::filesystem::path(original));
    WriteText(original, "taken at the last moment");
    std::vector<platform::PutBack> back{ { moved, original } };
    EXPECT_TRUE(FAILED(platform::PutItemsBack(back, false, nullptr)));
    EXPECT_EQ(ReadAll(original), "taken at the last moment");
    EXPECT_EQ(ReadAll(moved), "moved");
}
