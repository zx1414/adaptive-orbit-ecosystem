#include "app/ResearchEpisode.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <istream>
#include <locale>
#include <map>
#include <ostream>
#include <sstream>
#include <string>
#include <vector>

#include "sim/Simulation.h"

namespace agentsim::app {
namespace {

constexpr std::uint32_t terminated = 1, truncated = 2, auditOk = 4;

// Little-endian wire records for the Windows x64 build. Keep in sync with
// tools/agentsim_batch.py. No native bool, pointers or implicit padding.
struct FrameHeader {
    char magic[4] = {'A', 'S', 'B', '1'};
    std::uint32_t flags = 0;
    Tick tick;
    std::uint32_t rows, previousRows, sensorDim, nuclei, cyano, spores;
    double energy, nutrient, debris, injected, dissipated, matterResidual;
};

struct ObservationRow {
    EntityId id;
    double energy;
    double sensors[SensorVector::kDim];
    std::array<EntityId, 3> foodIds;
    std::array<double, 3> distances;
    double biteRadius;
    std::uint8_t spore[3], reserved[5]{};
};

struct OutcomeRow {
    EntityId id;
    double before, after, taken, absorbed;
    std::uint8_t alive, reserved[7]{};
};

static_assert(sizeof(FrameHeader) == 88 && sizeof(ObservationRow) == 272 && sizeof(OutcomeRow) == 48);

FrameHeader describe(const Simulation& sim, std::size_t rows, std::size_t previousRows) {
    FrameHeader h{};
    h.tick = sim.tick();
    h.rows = static_cast<std::uint32_t>(rows);
    h.previousRows = static_cast<std::uint32_t>(previousRows);
    h.sensorDim = SensorVector::kDim;
    h.nuclei = static_cast<std::uint32_t>(sim.nucleusCount());
    if (!h.nuclei) h.flags |= terminated;
    else if (h.tick >= sim.cfgProbe().world.maxTicks) h.flags |= truncated;
    if (sim.auditOk()) h.flags |= auditOk;
    h.spores = static_cast<std::uint32_t>(sim.cyano().sporeCount());
    h.cyano = static_cast<std::uint32_t>(sim.cyano().aliveCount()) - h.spores;
    h.energy = sim.totalEnergy();
    const auto matter = sim.matter();
    h.nutrient = matter.nutrient;
    h.debris = matter.debris;
    h.injected = sim.ledger().totalInjected();
    h.dissipated = sim.ledger().totalDissipated();
    h.matterResidual = matter.total() - matter.externalIn;
    return h;
}

bool validAction(const ActionVector& a) {
    return std::abs(a.dirX) <= 1.0 && std::abs(a.dirY) <= 1.0 &&
           a.speedScale >= 0.0 && a.speedScale <= 1.0 && a.boost >= 0.0 && a.boost <= 1.0;
}

struct BatchStream {
    std::vector<ObservationRow> current;
    std::vector<OutcomeRow> previous;
    std::vector<std::array<double, 4>> input;

    void write(std::ostream& out, const FrameHeader& header,
               const std::vector<AgentObservation>& observations,
               const std::vector<AgentOutcome>& outcomes) {
        current.resize(observations.size());
        for (std::size_t i = 0; i < current.size(); ++i) {
            const auto& obs = observations[i];
            auto& row = current[i];
            row.id = obs.id;
            row.energy = obs.energy;
            std::copy_n(obs.sensors.v, SensorVector::kDim, row.sensors);
            row.foodIds = obs.sensors.foodIds;
            row.distances = obs.sensors.foodDistance;
            row.biteRadius = obs.sensors.biteRadius;
            for (std::size_t k = 0; k < row.foodIds.size(); ++k)
                row.spore[k] = obs.sensors.foodIsSpore[k];
        }
        previous.clear();
        for (const auto& o : outcomes) {
            previous.push_back({o.id, o.energyBefore, o.energyAfter, o.materialTaken,
                                o.energyAbsorbed, static_cast<std::uint8_t>(o.alive)});
        }
        out.write(reinterpret_cast<const char*>(&header), sizeof(header));
        if (!current.empty()) out.write(reinterpret_cast<const char*>(current.data()),
            static_cast<std::streamsize>(current.size() * sizeof(ObservationRow)));
        if (!previous.empty()) out.write(reinterpret_cast<const char*>(previous.data()),
            static_cast<std::streamsize>(previous.size() * sizeof(OutcomeRow)));
        out.flush();
    }

    bool read(std::istream& in, std::vector<ActionVector>& actions, int& status) {
        // A zero count closes the episode. Never allocate based on an untrusted count.
        std::uint32_t count = 0;
        if (!in.read(reinterpret_cast<char*>(&count), sizeof(count))) {
            if (in.gcount() != 0) status = 2;
            return false;
        }
        if (count == 0) return false;
        status = 2;
        if (count != current.size()) return false;
        input.resize(count);
        if (!in.read(reinterpret_cast<char*>(input.data()),
                     static_cast<std::streamsize>(count * sizeof(input.front())))) return false;
        actions.assign(count, {});
        for (std::size_t i = 0; i < count; ++i) {
            auto& action = actions[i];
            action.dirX = input[i][0];
            action.dirY = input[i][1];
            action.speedScale = input[i][2];
            action.boost = input[i][3];
            if (!validAction(action)) return false;
        }
        status = 0;
        return true;
    }
};

void writeJson(std::ostream& out, const Simulation& sim, const FrameHeader& h,
               const std::vector<AgentObservation>& observations,
               const std::vector<AgentOutcome>& outcomes) {
    out << "{\"version\":1,\"tick\":" << h.tick
        << ",\"terminated\":" << std::boolalpha << ((h.flags & terminated) != 0)
        << ",\"truncated\":" << ((h.flags & truncated) != 0) << ",\"audit_ok\":" << sim.auditOk()
        << ",\"world\":{\"nuclei\":" << h.nuclei
        << ",\"cyano\":" << h.cyano
        << ",\"spores\":" << h.spores << ",\"energy\":" << h.energy
        << ",\"nutrient\":" << h.nutrient << ",\"debris\":" << h.debris
        << ",\"injected\":" << h.injected << ",\"dissipated\":" << h.dissipated
        << ",\"matter_residual\":" << h.matterResidual << "},\"observations\":[";
    bool first = true;
    for (const auto& observation : observations) {
        if (!first) out << ',';
        first = false;
        out << "{\"id\":\"" << observation.id << "\",\"energy\":" << observation.energy
            << ",\"sensors\":[";
        for (int i = 0; i < SensorVector::kDim; ++i) {
            if (i != 0) out << ',';
            out << observation.sensors.v[i];
        }
        out << "],\"food_ids\":[";
        for (std::size_t i = 0; i < observation.sensors.foodIds.size(); ++i) {
            if (i != 0) out << ',';
            const auto id = observation.sensors.foodIds[i];
            if (id == 0) out << "null";
            else out << '"' << id << '"';
        }
        out << "],\"food_distances\":[";
        for (std::size_t i = 0; i < observation.sensors.foodDistance.size(); ++i) {
            if (i != 0) out << ',';
            out << observation.sensors.foodDistance[i];
        }
        out << "],\"food_is_spore\":[";
        for (std::size_t i = 0; i < observation.sensors.foodIsSpore.size(); ++i) {
            if (i != 0) out << ',';
            out << observation.sensors.foodIsSpore[i];
        }
        out << "],\"bite_radius\":" << observation.sensors.biteRadius << '}';
    }
    out << "],\"outcomes\":[";
    first = true;
    for (const auto& outcome : outcomes) {
        if (!first) out << ',';
        first = false;
        out << "{\"id\":\"" << outcome.id << "\",\"energy_before\":" << outcome.energyBefore
            << ",\"energy_after\":" << outcome.energyAfter << ",\"alive\":" << outcome.alive
            << ",\"material_taken\":" << outcome.materialTaken
            << ",\"energy_absorbed\":" << outcome.energyAbsorbed << '}';
    }
    out << "],\"birth_ids\":[";
    if (sim.tick() != 0) {
        // Reproduction appends children, and compaction preserves survivor order.
        auto remaining = std::count_if(outcomes.begin(), outcomes.end(),
                                       [](const AgentOutcome& o) { return o.alive; });
        first = true;
        for (const Nucleus& nucleus : sim.nuclei()) {
            if (!nucleus.alive) continue;
            if (remaining > 0) { --remaining; continue; }
            if (!first) out << ',';
            first = false;
            out << '"' << nucleus.id << '"';
        }
    }
    out << "]}\n" << std::flush;
}

bool readActions(const std::string& line, const std::vector<AgentObservation>& observations,
                 std::vector<ActionVector>& actions) {
    std::istringstream in(line);
    in.imbue(std::locale::classic());
    std::string command;
    std::size_t count = 0;
    if (!(in >> command >> count) || command != "step" || count > observations.size()) return false;
    std::map<EntityId, std::size_t> indices;
    for (std::size_t i = 0; i < observations.size(); ++i) indices.emplace(observations[i].id, i);
    actions.assign(observations.size(), {});
    for (std::size_t i = 0; i < count; ++i) {
        std::string id;
        ActionVector action;
        if (!(in >> id >> action.dirX >> action.dirY >> action.speedScale >> action.boost) ||
            !validAction(action)) return false;
        EntityId entity = 0;
        const auto parsed = std::from_chars(id.data(), id.data() + id.size(), entity);
        if (parsed.ec != std::errc{} || parsed.ptr != id.data() + id.size()) return false;
        const auto index = indices.find(entity);
        if (index == indices.end()) return false;
        actions[index->second] = action;
        indices.erase(index);
    }
    in >> std::ws;
    return in.eof();
}

} // namespace

int runResearchEpisode(const SimConfig& config, bool audit, std::istream& in, std::ostream& out,
                       bool binary) {
    Simulation sim(config);
    sim.setAuditEnabled(audit);
    out.imbue(std::locale::classic());
    out << std::setprecision(17);
    BatchStream batch;
    int status = 0;
    std::vector<AgentOutcome> outcomes;
    const auto publish = [&](const std::vector<AgentObservation>& observations) {
        const auto header = describe(sim, observations.size(), outcomes.size());
        if (binary) batch.write(out, header, observations, outcomes);
        else writeJson(out, sim, header, observations, outcomes);
        if (!out) status = 4;
    };
    const Simulation::DecideBatch decide = [&](Tick tick,
            const std::vector<AgentObservation>& observations, std::vector<ActionVector>& actions) {
        publish(observations);
        if (status || tick >= config.world.maxTicks) return false;
        if (binary) return batch.read(in, actions, status);
        for (std::string line; std::getline(in, line);) {
            if (line == "close") return false;
            if (line.size() <= 1048576 && readActions(line, observations, actions)) return true;
            out << "{\"error\":\"invalid action batch\"}\n" << std::flush;
        }
        return false;
    };
    while (sim.nucleusCount() != 0 && sim.tick() < config.world.maxTicks && sim.auditOk()) {
        if (!sim.stepWithActions(decide, outcomes)) return status;
    }
    // Time limits need a final observation for value bootstrapping. Declining
    // the last batch leaves the world and its RNG untouched. JSON v1 historically
    // returns empty terminal observations, including at a time limit.
    if (binary && sim.nucleusCount() && sim.auditOk()) {
        sim.stepWithActions(decide, outcomes);
    } else {
        publish({});
    }
    return sim.auditOk() ? status : 3;
}

} // namespace agentsim::app
