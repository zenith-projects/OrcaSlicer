#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

// The settings one automation call changed, with what is needed to put them back.
struct SettingsChange
{
    struct Value
    {
        std::string                key;
        std::optional<std::string> before; // serialized; none: the config lacked the key
        std::optional<std::string> after;
        // The object or part that holds the value, by ObjectID, where it is not the change's target: a filament set on
        // an object clears its parts' own, and one set on an object's only part is the object's. 0: the target.
        std::size_t                owner = 0;
        // A password or a key: change_json() and a revert's conflicts name the setting and not its values.
        bool                       secret = false;
    };

    uint64_t    id      = 0; // given by ChangeLog::add()
    int64_t     time_ms = 0; // since the epoch
    std::string job;         // the call's job
    std::string plugin;      // the plugin whose code made the call, or empty

    std::string target = "global"; // as settings_set names it: global, object, part or height_range
    std::string name;              // the preset, or the object or part, as it was called at the time
    // Target global.
    std::string type;          // process, filament or printer
    std::size_t extruders = 0; // the printer's, which the length of a value per extruder follows
    // The other targets, by ObjectID: it names the same object after others are added, moved or deleted.
    std::size_t object_id = 0;
    std::size_t part_id   = 0;
    double      min_z     = 0.;
    double      max_z     = 0.;

    std::vector<Value> values;
    std::string        irreversible; // why the change cannot be reverted, in English; empty when it can
    bool               reverted = false;
};

nlohmann::json change_json(const SettingsChange& change);

// What reverting `change` writes, given what the settings hold now: `current` reads a value, none where the config lacks
// it. A value changed since, by a person or by a later call, is overwritten too and reported in `conflicts`.
struct RevertPlan
{
    std::vector<SettingsChange::Value> writes;    // those whose `before` differs from what is there
    nlohmann::json                     conflicts; // [{change_id, key, set, found, restored}]
};
RevertPlan plan_revert(const SettingsChange& change, const std::function<std::optional<std::string>(const SettingsChange::Value&)>& current);

// The settings changes automation made in the open project, oldest first, so that a person or an agent can revert them: a
// preset's change is not in the undo history, and an object's lies there among the person's own steps. A person's own
// changes are never recorded, nor is a revert. It keeps kMaxChanges, dropping the oldest. UI thread.
class ChangeLog
{
public:
    static constexpr std::size_t kMaxChanges = 500;

    // Returns the change's id; ids only grow, also across clear(). A change of no value is not kept: 0.
    uint64_t add(SettingsChange change);
    const SettingsChange* find(uint64_t id) const;
    const std::deque<SettingsChange>& changes() const { return m_changes; }
    // The changes that can still be reverted, newest first: the order to revert them all in.
    std::vector<uint64_t> revertible() const;
    // The next change of each value it set then starts from the value put back, so that reverting that one too does not
    // bring back a value this change had set.
    void mark_reverted(uint64_t id);
    // Another project was opened: its objects are others, and the changes before it are done with.
    void clear();

    // Called after each change of the log; empty for none.
    void set_listener(std::function<void()> listener) { m_listener = std::move(listener); }

private:
    void notify() const;

    std::deque<SettingsChange> m_changes;
    uint64_t                   m_next = 1;
    std::function<void()>      m_listener;
};

}}} // namespace Slic3r::GUI::Mcp
