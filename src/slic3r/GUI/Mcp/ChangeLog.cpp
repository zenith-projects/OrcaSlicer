#include "ChangeLog.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

json value_json(const std::optional<std::string>& value, bool secret)
{
    return !value ? json() : secret && !value->empty() ? json("\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2") : json(*value);
}

bool same_target(const SettingsChange& a, const SettingsChange& b)
{
    if (a.target != b.target)
        return false;
    if (a.target == "global")
        return a.type == b.type && a.name == b.name;
    return a.object_id == b.object_id && a.part_id == b.part_id && a.min_z == b.min_z && a.max_z == b.max_z;
}

} // namespace

json change_json(const SettingsChange& change)
{
    json values = json::array();
    for (const SettingsChange::Value& value : change.values) {
        json item{{"key", value.key}, {"before", value_json(value.before, value.secret)}, {"after", value_json(value.after, value.secret)}};
        if (value.owner != 0)
            item[value.owner == change.object_id ? "object_id" : "part_id"] = value.owner;
        values.push_back(std::move(item));
    }
    json out{{"change_id", change.id},  {"time_ms", change.time_ms}, {"target", change.target},
             {"name", change.name},     {"values", std::move(values)}, {"reverted", change.reverted},
             {"revertible", change.irreversible.empty()}};
    if (!change.irreversible.empty())
        out["reason"] = change.irreversible;
    if (!change.job.empty())
        out["job"] = change.job;
    if (!change.plugin.empty())
        out["plugin"] = change.plugin;
    if (change.target == "global") {
        out["type"] = change.type;
        return out;
    }
    out["object_id"] = change.object_id;
    if (change.part_id != 0)
        out["part_id"] = change.part_id;
    if (change.target == "height_range")
        out["height_range"] = {{"min_z", change.min_z}, {"max_z", change.max_z}};
    return out;
}

RevertPlan plan_revert(const SettingsChange& change, const std::function<std::optional<std::string>(const SettingsChange::Value&)>& current)
{
    RevertPlan plan{{}, json::array()};
    for (const SettingsChange::Value& value : change.values) {
        const std::optional<std::string> found = current(value);
        if (found == value.before)
            continue;
        if (found != value.after)
            plan.conflicts.push_back({{"change_id", change.id}, {"key", value.key}, {"set", value_json(value.after, value.secret)},
                                      {"found", value_json(found, value.secret)}, {"restored", value_json(value.before, value.secret)}});
        plan.writes.push_back(value);
    }
    return plan;
}

uint64_t ChangeLog::add(SettingsChange change)
{
    if (change.values.empty())
        return 0;
    change.id = m_next++;
    m_changes.push_back(std::move(change));
    if (m_changes.size() > kMaxChanges)
        m_changes.pop_front();
    notify();
    return m_changes.back().id;
}

const SettingsChange* ChangeLog::find(uint64_t id) const
{
    const auto found = std::find_if(m_changes.begin(), m_changes.end(), [id](const SettingsChange& change) { return change.id == id; });
    return found == m_changes.end() ? nullptr : &*found;
}

std::vector<uint64_t> ChangeLog::revertible() const
{
    std::vector<uint64_t> ids;
    for (auto change = m_changes.rbegin(); change != m_changes.rend(); ++change)
        if (!change->reverted && change->irreversible.empty())
            ids.push_back(change->id);
    return ids;
}

void ChangeLog::mark_reverted(uint64_t id)
{
    const auto found = std::find_if(m_changes.begin(), m_changes.end(), [id](const SettingsChange& change) { return change.id == id; });
    if (found == m_changes.end() || found->reverted)
        return;
    found->reverted = true;
    for (const SettingsChange::Value& value : found->values)
        for (auto later = std::next(found); later != m_changes.end(); ++later) {
            if (later->reverted || !same_target(*later, *found))
                continue;
            const auto next = std::find_if(later->values.begin(), later->values.end(), [&value](const SettingsChange::Value& other) {
                return other.key == value.key && other.owner == value.owner;
            });
            if (next == later->values.end())
                continue;
            if (next->before == value.after)
                next->before = value.before;
            break;
        }
    notify();
}

void ChangeLog::clear()
{
    if (m_changes.empty())
        return;
    m_changes.clear();
    notify();
}

void ChangeLog::notify() const
{
    if (m_listener)
        m_listener();
}

}}} // namespace Slic3r::GUI::Mcp
