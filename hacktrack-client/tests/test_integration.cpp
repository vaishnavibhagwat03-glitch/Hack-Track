// Report Table 3 test cases, end to end against a real server.
// Run through scripts/integration.mjs, which starts a fresh server on port 4100.
#include <cstdlib>
#include <functional>

#include "../src/core/ApiError.h"
#include "../src/core/Clock.h"
#include "../src/modules/HackTrack.h"
#include "TestFramework.h"

using namespace ht;

static int port() { const char* p = std::getenv("HT_TEST_PORT"); return p ? std::atoi(p) : 4100; }

static std::string expectError(const std::function<void()>& fn) {
    try { fn(); } catch (const ApiError& e) { return e.code; }
    return "no error";
}

static std::string login(HackTrack& app, const char* email, const char* pw) {
    return app.login({{"email", email}, {"password", pw}})["token"];
}

TEST("1. Login with wrong password: 401 shown") {
    HackTrack app("127.0.0.1", port());
    int status = 0;
    try { app.login({{"email", "admin@hacktrack.dev"}, {"password", "wrong"}}); }
    catch (const ApiError& e) { status = e.status; CHECK_EQ(e.code, std::string("InvalidCredentials")); }
    CHECK_EQ(status, 401);
    CHECK_EQ(app.queue().retries(), 0);  // 4xx is final: not retried
}

TEST("Repeated wrong passwords lock that address out, without contacting the server") {
    HackTrack app("127.0.0.1", port());
    for (int i = 0; i < HackTrack::kMaxFailsPerAccount; ++i)
        CHECK_EQ(expectError([&] { app.login({{"email", "admin@hacktrack.dev"}, {"password", "guess"}}, "203.0.113.7"); }),
                 std::string("InvalidCredentials"));
    int sent = app.queue().sent();
    int status = 0;
    try { app.login({{"email", "ADMIN@hacktrack.dev"}, {"password", "admin123"}}, "203.0.113.7"); }  // even the right password
    catch (const ApiError& e) { status = e.status; CHECK_EQ(e.code, std::string("TooManyAttempts")); }
    CHECK_EQ(status, 429);
    CHECK_EQ(app.queue().sent(), sent);  // refused in the client: nothing sent
    // Another address is not affected, and a correct sign-in there works.
    CHECK(!app.login({{"email", "admin@hacktrack.dev"}, {"password", "admin123"}}, "198.51.100.9")["token"].get<std::string>().empty());
}

TEST("2. Server stopped: 3 retries, then network error") {
    HackTrack app("127.0.0.1", 4999);  // nothing listens here
    app.queue().retryDelayMs = 5;
    CHECK_EQ(expectError([&] { app.login({{"email", "x@y.z"}, {"password", "x"}}); }), std::string("NetworkError"));
    CHECK_EQ(app.queue().sent(), 4);     // 1 attempt + 3 retries
    CHECK_EQ(app.queue().retries(), 3);
}

TEST("3. Submit after deadline: DeadlinePassed, nothing sent") {
    HackTrack app("127.0.0.1", port());
    std::string admin = login(app, "admin@hacktrack.dev", "admin123");
    // The start moves too: the server keeps start < deadline < results.
    json before = app.updateEvent(admin, {{"startsAt", "2000-01-01T00:00:00Z"}, {"deadline", "2001-01-01T00:00:00Z"}});
    std::string p = login(app, "participant@hacktrack.dev", "participant123");
    app.submission(p);  // warm the cache
    long long sent = app.queue().sent();
    CHECK_EQ(expectError([&] { app.submitProject(p); }), std::string("DeadlinePassed"));
    CHECK_EQ(app.queue().sent(), sent);  // the request never left the client
    app.undo(admin);                      // restore the deadline through the undo stack
    CHECK(app.bootstrap(admin)["event"]["deadline"].get<std::string>() > nowIso());
}

TEST("4. Join a second team: rejected") {
    HackTrack app("127.0.0.1", port());
    std::string p = login(app, "participant@hacktrack.dev", "participant123");
    CHECK_EQ(expectError([&] { app.joinTeam(p, {{"inviteCode", "ANYCODE"}}); }), std::string("AlreadyInTeam"));
    CHECK_EQ(expectError([&] { app.createTeam(p, {{"name", "Second Team"}}); }), std::string("AlreadyInTeam"));
}

TEST("5. Assign judges with conflicts: no judge gets a conflicting team") {
    HackTrack app("127.0.0.1", port());
    std::string admin = login(app, "admin@hacktrack.dev", "admin123");
    json r = app.runAssignment(admin, {{"mode", "fill"}});
    CHECK(r["created"].get<int>() > 0);
    CHECK(r["conflictsAvoided"].get<long long>() > 0);
    json conflicts = app.conflicts(admin)["conflicts"];
    json teams = app.listTeams(admin);
    json overview = app.judgingOverview(admin);  // a temporary's ["assignments"] would dangle in the loop
    CHECK(overview["assignments"].size() > 0);
    for (const json& a : overview["assignments"]) {
        std::string teamId;
        for (const json& t : teams) if (t["projectId"] == a["projectId"]) teamId = t["id"];
        for (const json& c : conflicts) CHECK(!(c["judgeId"] == a["judgeId"] && c["teamId"] == teamId));
    }
    app.undo(admin);
}

TEST("6. Team conflicts with every judge: shortage reported") {
    HackTrack app("127.0.0.1", port());
    std::string admin = login(app, "admin@hacktrack.dev", "admin123");
    json judges = app.bootstrap(admin)["judges"];
    int added = 0;
    for (const json& j : judges) {
        try { app.addConflict(admin, {{"judgeId", j["id"]}, {"teamId", "t01"}, {"reason", "test"}}); ++added; } catch (const ApiError&) {}
    }
    json r = app.runAssignment(admin, {{"mode", "fill"}});
    bool found = false;
    for (const json& s : r["shortages"]) if (s["name"] == "Tribunal") found = s["assigned"] == 0;
    CHECK(found);
    CHECK(!r["complete"].get<bool>());
    app.undo(admin);                                // assignment
    for (int i = 0; i < added; ++i) app.undo(admin);  // conflicts
}

TEST("7. Score above maximum: InvalidScore, nothing sent") {
    HackTrack app("127.0.0.1", port());
    std::string admin = login(app, "admin@hacktrack.dev", "admin123");
    app.runAssignment(admin, {{"mode", "fill"}});
    std::string j = login(app, "judge@hacktrack.dev", "judge123");
    json q = app.judgeQueue(j)["queue"];
    CHECK(q.size() > 0);
    int pid = q[0]["projectId"];
    long long sent = app.queue().sent();
    CHECK_EQ(expectError([&] { app.saveScore(j, pid, {{"scores", {{"impact", 11}}}}); }), std::string("InvalidScore"));
    CHECK_EQ(app.queue().sent(), sent);
    json ok = app.saveScore(j, pid, {{"scores", {{"impact", 9}}}});
    CHECK_EQ(ok["status"], std::string("in_progress"));
    app.undo(admin);
}

TEST("8. Undo a team deletion: team restored with its members") {
    HackTrack app("127.0.0.1", port());
    std::string admin = login(app, "admin@hacktrack.dev", "admin123");
    auto members = [&](const char* id) {
        for (const json& t : app.listTeams(admin)) if (t["id"] == id) return (int)t["members"].size();
        return -1;
    };
    int before = members("t05");
    CHECK(before > 0);
    app.deleteTeam(admin, "t05");
    CHECK_EQ(members("t05"), -1);
    app.undo(admin);
    CHECK_EQ(members("t05"), before);
}

TEST("Session role is cached in the hash table (no server call)") {
    HackTrack app("127.0.0.1", port());
    std::string t = login(app, "judge@hacktrack.dev", "judge123");
    long long sent = app.queue().sent();
    CHECK_EQ(app.me(t)["role"], std::string("judge"));
    CHECK_EQ(app.queue().sent(), sent);
    CHECK_EQ(expectError([&] { app.users(t); }), std::string("Forbidden"));  // refused before sending
    CHECK_EQ(app.queue().sent(), sent);
}

TEST("Judges and admins cannot vote: refused in the client, nothing sent") {
    HackTrack app("127.0.0.1", port());
    std::string j = login(app, "judge@hacktrack.dev", "judge123");
    std::string admin = login(app, "admin@hacktrack.dev", "admin123");
    long long sent = app.queue().sent();
    CHECK_EQ(expectError([&] { app.castVote(j, 47); }), std::string("Forbidden"));
    CHECK_EQ(expectError([&] { app.castVote(admin, 47); }), std::string("Forbidden"));
    CHECK_EQ(app.queue().sent(), sent);
}

TEST("Another team's draft is hidden; your own draft is visible") {
    HackTrack app("127.0.0.1", port());
    std::string own = login(app, "participant@hacktrack.dev", "participant123");  // Void Runners, project 12 is a draft
    std::string solo = login(app, "solo@hacktrack.dev", "participant123");
    auto lists = [&](const std::string& t, int id) {
        json res = app.listProjects(t, "id", "", "");  // keep it alive: a temporary's ["projects"] would dangle
        for (const json& p : res["projects"]) if (p["id"] == id) return true;
        return false;
    };
    CHECK(lists(own, 12));
    CHECK(!lists(solo, 12));
    CHECK_EQ(expectError([&] { app.getProject(solo, 12); }), std::string("NotFound"));
    CHECK_EQ(app.getProject(own, 12)["project"]["id"].get<int>(), 12);
}

TEST("Demoting a judge, then undo: same judge id, scores and conflicts come back") {
    HackTrack app("127.0.0.1", port());
    std::string admin = login(app, "admin@hacktrack.dev", "admin123");
    app.runAssignment(admin, {{"mode", "fill"}});
    std::string j = login(app, "judge@hacktrack.dev", "judge123");
    json q = app.judgeQueue(j)["queue"];
    CHECK(q.size() > 0);
    int pid = q[0]["projectId"];
    json scores = json::object();
    std::function<void(const json&)> walk = [&](const json& nodes) {  // every leaf criterion, any depth
        for (const json& n : nodes) {
            if (n.contains("children") && n["children"].is_array()) walk(n["children"]);
            else scores[n["id"].get<std::string>()] = 7;
        }
    };
    json rubric = app.bootstrap(j)["rubric"];
    walk(rubric);
    app.saveScore(j, pid, {{"scores", scores}, {"action", "submit"}});
    auto count = [&](const char* what) {
        json o = app.judgingOverview(admin);
        int n = 0;
        for (const json& a : o["assignments"]) if (a["judgeId"] == "JUDGE_014" && (std::string(what) == "all" || a["status"] == what)) ++n;
        return n;
    };
    auto conflictCount = [&] {
        json c = app.conflicts(admin);
        int n = 0;
        for (const json& x : c["conflicts"]) if (x["judgeId"] == "JUDGE_014") ++n;
        return n;
    };
    int assigned = count("all"), conflictsBefore = conflictCount();
    CHECK_EQ(count("submitted"), 1);
    std::string uid = app.me(j)["id"];
    app.setRole(admin, uid, {{"role", "participant"}});
    CHECK_EQ(count("all"), 0);
    app.undo(admin);
    CHECK_EQ(count("all"), assigned);
    CHECK_EQ(count("submitted"), 1);
    CHECK_EQ(conflictCount(), conflictsBefore);
    app.undo(admin);  // the assignment run
}

TEST("Join by invite code: the client never holds other teams' codes; the server resolves it") {
    HackTrack app("127.0.0.1", port());
    std::string admin = login(app, "admin@hacktrack.dev", "admin123");
    std::string code;
    {
        json teams = app.listTeams(admin);
        for (const json& t : teams) if (t["id"] == "t04" && t["members"].size() < 5) code = t["inviteCode"];
    }
    CHECK(!code.empty());
    HackTrack fresh("127.0.0.1", port());  // a separate client, as a joiner would use
    std::string solo = login(fresh, "solo@hacktrack.dev", "participant123");
    {
        json teams = fresh.listTeams(solo);
        for (const json& t : teams) CHECK(!t.contains("inviteCode"));
    }
    CHECK_EQ(expectError([&] { fresh.joinTeam(solo, {{"inviteCode", "NOPE00"}}); }), std::string("InvalidInviteCode"));
    json joined = fresh.joinTeam(solo, {{"inviteCode", code}});
    CHECK_EQ(joined["id"], std::string("t04"));
    fresh.leaveTeam(solo);  // leave the database as it was
}

int main() { return httest::runAll(); }
