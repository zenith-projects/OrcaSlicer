#include <catch2/catch_test_macros.hpp>

#include "slic3r/GUI/Mcp/ChangeLog.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r::GUI::Mcp;
using nlohmann::json;

namespace {

SettingsChange preset_change(std::vector<SettingsChange::Value> values)
{
    SettingsChange change;
    change.type   = "process";
    change.name   = "0.20mm Standard";
    change.values = std::move(values);
    return change;
}

// The settings a plan is made against and written to.
using Settings = std::map<std::string, std::string>;

RevertPlan plan_on(const Settings& settings, const SettingsChange& change)
{
    return plan_revert(change, [&settings](const SettingsChange::Value& value) -> std::optional<std::string> {
        const auto found = settings.find(value.key);
        return found == settings.end() ? std::nullopt : std::make_optional(found->second);
    });
}

void write(Settings& settings, const RevertPlan& plan)
{
    for (const SettingsChange::Value& value : plan.writes)
        if (value.before)
            settings[value.key] = *value.before;
        else
            settings.erase(value.key);
}

} // namespace

TEST_CASE("a revert puts back each value a change replaced, added or removed", "[ChangeLog]")
{
    const SettingsChange change = preset_change({{"layer_height", "0.2", "0.28"}, {"brim_width", std::nullopt, "5"}, {"wall_loops", "2", std::nullopt}});
    Settings             settings{{"layer_height", "0.28"}, {"brim_width", "5"}, {"seam", "back"}};

    const RevertPlan plan = plan_on(settings, change);
    write(settings, plan);

    CHECK(settings == Settings{{"layer_height", "0.2"}, {"wall_loops", "2"}, {"seam", "back"}});
    CHECK(plan.conflicts.empty());
}

TEST_CASE("a revert overwrites a value edited since and reports it", "[ChangeLog]")
{
    SettingsChange change = preset_change({{"layer_height", "0.2", "0.28"}, {"wall_loops", "2", "4"}});
    change.id             = 7;
    Settings settings{{"layer_height", "0.16"}, {"wall_loops", "4"}};

    const RevertPlan plan = plan_on(settings, change);
    write(settings, plan);

    CHECK(settings == Settings{{"layer_height", "0.2"}, {"wall_loops", "2"}});
    CHECK(plan.conflicts == json::array({{{"change_id", 7}, {"key", "layer_height"}, {"set", "0.28"}, {"found", "0.16"}, {"restored", "0.2"}}}));
}

TEST_CASE("a value that is back already is neither written nor a conflict", "[ChangeLog]")
{
    const RevertPlan plan = plan_on({{"layer_height", "0.2"}}, preset_change({{"layer_height", "0.2", "0.28"}}));
    CHECK(plan.writes.empty());
    CHECK(plan.conflicts.empty());
}

TEST_CASE("reverting everything, newest first, ends at the values before the first change", "[ChangeLog]")
{
    ChangeLog log;
    log.add(preset_change({{"layer_height", "0.2", "0.24"}}));
    log.add(preset_change({{"layer_height", "0.24", "0.28"}, {"wall_loops", "2", "3"}}));
    Settings settings{{"layer_height", "0.28"}, {"wall_loops", "3"}};

    for (const uint64_t id : log.revertible()) {
        const RevertPlan plan = plan_on(settings, *log.find(id));
        CHECK(plan.conflicts.empty());
        write(settings, plan);
        log.mark_reverted(id);
    }

    CHECK(settings == Settings{{"layer_height", "0.2"}, {"wall_loops", "2"}});
    CHECK(log.revertible().empty());
    CHECK(log.changes().size() == 2);
}

TEST_CASE("reverting an old change and then the rest ends at the values before the first change", "[ChangeLog]")
{
    ChangeLog      log;
    const uint64_t old = log.add(preset_change({{"wall_loops", "2", "5"}}));
    SettingsChange other = preset_change({{"wall_loops", "5", "9"}});
    other.name           = "Another preset";
    const uint64_t apart = log.add(std::move(other));
    const uint64_t last  = log.add(preset_change({{"wall_loops", "5", "6"}}));
    Settings       settings{{"wall_loops", "6"}};

    write(settings, plan_on(settings, *log.find(old)));
    log.mark_reverted(old);
    CHECK(settings == Settings{{"wall_loops", "2"}});

    const RevertPlan plan = plan_on(settings, *log.find(last));
    CHECK(plan.writes.empty());
    CHECK(plan.conflicts.empty());
    // The same setting of another preset is another value.
    CHECK(log.find(apart)->values.front().before == "5");
}

TEST_CASE("a change made over a person's edit still reverts to that edit", "[ChangeLog]")
{
    ChangeLog      log;
    const uint64_t old  = log.add(preset_change({{"wall_loops", "2", "5"}}));
    const uint64_t last = log.add(preset_change({{"wall_loops", "4", "6"}}));
    log.mark_reverted(old);
    CHECK(log.find(last)->values.front().before == "4");
}

TEST_CASE("a change that can't be reverted is listed with the reason and left out of a revert", "[ChangeLog]")
{
    ChangeLog      log;
    SettingsChange change = preset_change({{"nozzle_diameter", "0.4", "0.6"}});
    change.irreversible   = "it selected another preset";
    const uint64_t id     = log.add(std::move(change));

    CHECK(log.revertible().empty());
    const json listed = change_json(*log.find(id));
    CHECK(listed["revertible"] == false);
    CHECK(listed["reason"] == "it selected another preset");
}

TEST_CASE("a listed change names its target by id, and the owner of a value held elsewhere", "[ChangeLog]")
{
    SettingsChange change;
    change.target    = "height_range";
    change.object_id = 12;
    change.min_z     = 1.;
    change.max_z     = 2.;
    change.values    = {{"extruder", "1", "2"}, {"extruder", "3", std::nullopt, 15}};

    const json listed = change_json(change);
    CHECK(listed["object_id"] == 12);
    CHECK(listed["height_range"] == json{{"min_z", 1.}, {"max_z", 2.}});
    CHECK_FALSE(listed.contains("type"));
    CHECK_FALSE(listed["values"][0].contains("part_id"));
    CHECK(listed["values"][1]["part_id"] == 15);
    CHECK(listed["values"][1]["after"].is_null());
}

TEST_CASE("the log keeps the newest changes, and its ids are never reused", "[ChangeLog]")
{
    ChangeLog log;
    int       notified = 0;
    log.set_listener([&notified] { ++notified; });

    CHECK(log.add(preset_change({})) == 0);
    CHECK(notified == 0);

    uint64_t last = 0;
    for (std::size_t i = 0; i < ChangeLog::kMaxChanges + 1; ++i)
        last = log.add(preset_change({{"wall_loops", "2", "3"}}));
    CHECK(log.changes().size() == ChangeLog::kMaxChanges);
    CHECK(log.find(1) == nullptr);
    CHECK(log.find(last) != nullptr);
    CHECK(notified == int(ChangeLog::kMaxChanges) + 1);

    log.clear();
    CHECK(log.changes().empty());
    CHECK(log.add(preset_change({{"wall_loops", "2", "3"}})) == last + 1);
}

TEST_CASE("a secret's values are named nowhere, and it is still put back", "[ChangeLog]")
{
    SettingsChange change = preset_change({{"printhost_apikey", "old-key", "new-key", 0, true}});
    const RevertPlan plan = plan_on({{"printhost_apikey", "third-key"}}, change);

    REQUIRE(plan.writes.size() == 1);
    CHECK(plan.writes.front().before == "old-key");
    const std::string shown = change_json(change).dump() + plan.conflicts.dump();
    CHECK(shown.find("printhost_apikey") != std::string::npos);
    CHECK(shown.find("-key") == std::string::npos);
}
