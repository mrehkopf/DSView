/* Regression tests for logic stacking reference alignment and drift correction.
 *
 * Simulated analyzers sample the same signals. Each secondary's clock runs at a
 * known ppm offset and its sync trigger fires with a latency. After merging,
 * every secondary's copy of an independent data signal must line up with the
 * master's copy across the whole capture. */
#include "pv/data/logicstackingmerger.h"
#include "pv/data/logicsnapshot.h"

#include <QRegularExpression>
#include <QStringList>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <map>
#include <random>
#include <string>
#include <vector>

using namespace pv;
using namespace pv::data;

namespace {

const int kReferenceChannel = 3;
const int kDataChannel = 5;
const uint64_t kSamplerate = 250000000ULL;
const uint64_t kSamples = 1ULL << 24;
const ds_device_handle kMaster = 1;
// Secondary k (A{k+2}) has handle kSecondary + k
const ds_device_handle kSecondary = 2;

// The channels each analyzer captures, as ds_get_device_channels_by_handle()
// reports them; analyzers not listed capture the reference and data channels
std::map<ds_device_handle, GSList*> device_channels;
std::vector<sr_channel*> channel_storage;
GSList *channel_list = NULL;
int failures = 0;

GSList* make_channel_list(const std::vector<int> &inputs)
{
    GSList *list = NULL;
    for (int input : inputs) {
        sr_channel *ch = new sr_channel();
        memset(ch, 0, sizeof(*ch));
        ch->index = (uint16_t)input;
        ch->type = SR_CHANNEL_LOGIC;
        ch->enabled = TRUE;
        channel_storage.push_back(ch);
        list = g_slist_append(list, ch);
    }
    return list;
}

void check(bool success, const std::string &description)
{
    if (!success) {
        std::cerr << "FAIL: " << description << '\n';
        ++failures;
    }
}

enum SignalKind { Clock, RandomBits, RandomGaps, Pulses, SinglePulse, Constant, LoopThenBits };

struct Signal
{
    SignalKind kind;
    double period;
    double loop_period = 400;     // LoopThenBits only
    double width = 1000;          // Pulses only: pulse width in samples
    double quiet = 0;             // no edges before this sample
};

struct Secondary
{
    double ppm = 30;              // the secondary's clock runs faster by this much
    double latency = 0;           // sync trigger latency in master samples
    int64_t manual_shift_ps = 0;
    double phase = -1;            // secondary sample phase, random if negative
    bool unrelated = false;       // the secondary's reference carries another signal
    bool silent = false;          // never saw the sync trigger: ends without data or a trigger
    int sync_channel = 0;
    std::vector<int> inputs;      // captured inputs, sorted; empty for reference and data only
};

// The Secondary fields describe A2; `more` adds A3, A4, ...
struct Scenario : Secondary
{
    explicit Scenario(const char *n) : name(n) {}

    std::string name;
    Signal reference = {RandomBits, 250};
    double trigger_fraction = 0.5;
    int64_t pre_trigger = -1;     // secondaries' pre-trigger samples; -1: 4096 + 512 per analyzer
    int64_t extra_samples = -1;   // secondaries' samples beyond the master's; -1: 8192 + 512 per analyzer
    bool align = true;
    bool drift = true;
    int edge_mode = LogicStackingReferenceRising;
    int glitches = 0;             // 1-sample pulses on the master's reference only
    std::vector<int> master_inputs;
    std::vector<Secondary> more;

    std::vector<Secondary> secondaries() const
    {
        std::vector<Secondary> all(1, *this);
        all.insert(all.end(), more.begin(), more.end());
        return all;
    }
};

typedef std::vector<std::pair<int64_t, int64_t> > Errors;

struct Result
{
    bool merged = false;
    QString warning;    // every message of the merge, as logged
    QString popup;      // the problems among them, shown to the user
    // per secondary: master data edge, offset of the matching secondary edge in the merged output
    std::vector<Errors> errors;
};

std::vector<long double> make_edges(const Signal &signal, long double t0, long double t1, std::mt19937_64 &rng)
{
    std::uniform_real_distribution<double> uniform(0.0, 1.0);
    std::vector<long double> edges;

    switch (signal.kind) {
    case Clock:
        for (long double t = t0 + uniform(rng) * signal.period / 2; t < t1; t += signal.period / 2)
            edges.push_back(t);
        break;
    case RandomBits: {
        int level = 0;
        for (long double t = t0 + uniform(rng) * signal.period; t < t1; t += signal.period) {
            const int bit = uniform(rng) < 0.5 ? 1 : 0;
            if (bit != level) {
                edges.push_back(t);
                level = bit;
            }
        }
        break;
    }
    case RandomGaps:
        for (long double t = t0 + uniform(rng) * signal.period; t < t1;
             t += signal.period * (1.0 + 3.0 * uniform(rng)))
            edges.push_back(t);
        break;
    case Pulses:
        // `width`-sample pulses, like a pulse-per-second signal
        for (long double t = signal.period / 3; t < t1; t += signal.period) {
            edges.push_back(t);
            edges.push_back(t + signal.width);
        }
        break;
    case SinglePulse:
        // A 1000.5-sample pulse at `period`
        edges.push_back(signal.period);
        edges.push_back(signal.period + 1000.5);
        break;
    case Constant:
        break;
    case LoopThenBits: {
        // A program loop repeating every `loop_period` samples until sample
        // 120000, like a CPU waiting after reset, then random bits with `period`
        const long double loop_end = 120000;
        const long double step = signal.loop_period / 2;
        long double t = t0 + uniform(rng) * step;
        for (; t < std::min(t1, loop_end); t += step)
            edges.push_back(t);
        int level = (int)(edges.size() % 2);
        for (t = std::max(t, loop_end); t < t1; t += signal.period) {
            const int bit = uniform(rng) < 0.5 ? 1 : 0;
            if (bit != level) {
                edges.push_back(t);
                level = bit;
            }
        }
        break;
    }
    }

    // An even number of edges goes, so the level after the quiet stretch is kept
    if (signal.quiet > 0) {
        size_t quiet_edges = std::lower_bound(edges.begin(), edges.end(), (long double)signal.quiet) - edges.begin();
        quiet_edges -= quiet_edges % 2;
        edges.erase(edges.begin(), edges.begin() + quiet_edges);
    }

    return edges;
}

std::vector<int> default_inputs()
{
    return {kReferenceChannel, kDataChannel};
}

// LA_CROSS_DATA for the captured inputs, which include the reference and data
// channels; every other input is high, so a channel taken from the wrong word
// shows up as a data error. Sample j is taken at time_of(j).
template <typename TimeOf>
std::vector<uint64_t> sample(const std::vector<long double> &reference,
                             const std::vector<long double> &data,
                             uint64_t count,
                             TimeOf time_of,
                             const std::vector<int> &captured)
{
    const size_t width = captured.size();
    std::vector<uint64_t> words((count + 63) / 64 * width, 0);
    const std::vector<long double> *inputs[2] = {&reference, &data};
    size_t column[2] = {0, 0};
    for (size_t c = 0; c < width; c++) {
        if (captured[c] == kReferenceChannel)
            column[0] = c;
        else if (captured[c] == kDataChannel)
            column[1] = c;
        else
            for (uint64_t block = 0; block < (count + 63) / 64; block++)
                words[block * width + c] = ~0ULL;
    }
    size_t next_edge[2] = {0, 0};
    int level[2] = {0, 0};

    for (uint64_t j = 0; j < count; j++) {
        const long double t = time_of(j);
        for (int ch = 0; ch < 2; ch++) {
            const std::vector<long double> &edges = *inputs[ch];
            while (next_edge[ch] < edges.size() && edges[next_edge[ch]] <= t) {
                level[ch] ^= 1;
                next_edge[ch]++;
            }
            if (level[ch])
                words[j / 64 * width + column[ch]] |= 1ULL << (j & 63);
        }
    }

    return words;
}

void feed(LogicStackingMerger &merger, ds_device_handle handle, std::vector<uint64_t> &words)
{
    const size_t chunk = 1 << 16;
    for (size_t i = 0; i < words.size(); i += chunk) {
        sr_datafeed_logic logic;
        memset(&logic, 0, sizeof(logic));
        logic.format = LA_CROSS_DATA;
        logic.unitsize = 1;
        logic.data = &words[i];
        logic.length = std::min(chunk, words.size() - i) * sizeof(uint64_t);
        merger.append_logic(handle, logic);
    }
}

// Compares merged channel `column` with the master's copy in column 0
Errors data_errors(const std::vector<uint64_t> &words, size_t columns, size_t column)
{
    // [master, secondary][level after the edge]
    std::vector<int64_t> edges[2][2];
    const size_t compared[2] = {0, column};
    for (int ch = 0; ch < 2; ch++) {
        const size_t col = compared[ch];
        int previous = (int)(words[col] & 1);
        for (uint64_t i = 1; i < kSamples; i++) {
            const int level = (int)((words[i / 64 * columns + col] >> (i & 63)) & 1);
            if (level != previous)
                edges[ch][level].push_back((int64_t)i);
            previous = level;
        }
    }

    Errors errors;
    for (int polarity = 0; polarity < 2; polarity++) {
        const std::vector<int64_t> &secondary = edges[1][polarity];
        for (int64_t edge : edges[0][polarity]) {
            // Edges at the very ends may be shifted out of the merged range
            if (edge < 16 || edge >= (int64_t)kSamples - 16)
                continue;

            int64_t error = std::numeric_limits<int64_t>::max();
            std::vector<int64_t>::const_iterator it = std::lower_bound(secondary.begin(), secondary.end(), edge);
            if (it != secondary.end())
                error = *it - edge;
            if (it != secondary.begin() && edge - *(it - 1) < std::llabs(error))
                error = *(it - 1) - edge;
            errors.push_back(std::make_pair(edge, error));
        }
    }

    return errors;
}

Result run(const Scenario &s)
{
    std::mt19937_64 rng(1);
    std::uniform_real_distribution<double> uniform(0.0, 1.0);
    const std::vector<Secondary> secondaries = s.secondaries();
    const size_t count = secondaries.size();
    const uint64_t master_trigger = (uint64_t)(kSamples * s.trigger_fraction);
    const long double random_phase = uniform(rng);

    std::vector<uint64_t> secondary_trigger(count);
    std::vector<uint64_t> secondary_samples(count);
    std::vector<long double> rate(count);
    std::vector<long double> phase(count);
    for (size_t k = 0; k < count; k++) {
        // Later analyzers buffer a little more pre-trigger data
        secondary_trigger[k] = master_trigger + (s.pre_trigger >= 0 ? s.pre_trigger : 4096 + 512 * (int64_t)k);
        secondary_samples[k] = kSamples + (s.extra_samples >= 0 ? s.extra_samples : 8192 + 512 * (int64_t)k);
        rate[k] = 1.0L + secondaries[k].ppm * 1e-6L;
        const long double drawn = k == 0 ? random_phase : uniform(rng);
        phase[k] = secondaries[k].phase < 0 ? drawn : secondaries[k].phase;
    }

    // Secondary k's sync trigger fires `latency` master samples after the master's trigger
    auto secondary_time = [&](size_t k, uint64_t j) {
        return (long double)master_trigger + secondaries[k].latency +
               ((long double)j - secondary_trigger[k] + phase[k]) / rate[k];
    };

    long double t0 = -10;
    long double t1 = (long double)kSamples + 10;
    for (size_t k = 0; k < count; k++) {
        t0 = std::min(t0, secondary_time(k, 0) - 10);
        t1 = std::max(t1, secondary_time(k, secondary_samples[k]) + 10);
    }
    const std::vector<long double> reference = make_edges(s.reference, t0, t1, rng);
    const Signal data_signal = {RandomGaps, 2000};
    const std::vector<long double> data = make_edges(data_signal, t0, t1, rng);

    std::vector<long double> master_reference = reference;
    for (int i = 0; i < s.glitches; i++) {
        const long double t = uniform(rng) * kSamples;
        master_reference.push_back(t);
        master_reference.push_back(t + 1);
    }
    std::sort(master_reference.begin(), master_reference.end());

    std::vector<std::vector<long double> > secondary_reference(count, reference);
    for (size_t k = 0; k < count; k++) {
        if (secondaries[k].unrelated) {
            const Signal other = {RandomGaps, s.reference.period};
            secondary_reference[k] = make_edges(other, t0, t1, rng);
        }
    }

    LogicStackingConfig config;
    config.enabled = true;
    config.master_handle = kMaster;
    config.master_reference_channel = kReferenceChannel;
    config.reference_alignment_enabled = s.align;
    config.drift_correction_enabled = s.drift;
    config.reference_edge_mode = s.edge_mode;
    for (size_t k = 0; k < count; k++) {
        LogicStackingSecondary secondary;
        secondary.handle = kSecondary + (ds_device_handle)k;
        secondary.sync_channel = secondaries[k].sync_channel;
        secondary.manual_shift_ps = secondaries[k].manual_shift_ps;
        secondary.reference_channel = kReferenceChannel;
        config.secondaries.push_back(secondary);
    }

    LogicStackingMerger merger;
    merger.reset(config, kSamples, kSamplerate);

    device_channels.clear();
    {
        const std::vector<int> inputs = s.master_inputs.empty() ? default_inputs() : s.master_inputs;
        device_channels[kMaster] = make_channel_list(inputs);
        std::vector<uint64_t> master_words =
            sample(master_reference, data, kSamples, [](uint64_t i) { return (long double)i; }, inputs);
        feed(merger, kMaster, master_words);
    }
    for (size_t k = 0; k < count; k++) {
        const std::vector<int> inputs = secondaries[k].inputs.empty() ? default_inputs() : secondaries[k].inputs;
        device_channels[kSecondary + (ds_device_handle)k] = make_channel_list(inputs);
        if (secondaries[k].silent)
            continue;
        std::vector<uint64_t> secondary_words =
            sample(secondary_reference[k], data, secondary_samples[k],
                   [&](uint64_t j) { return secondary_time(k, j); }, inputs);
        feed(merger, kSecondary + (ds_device_handle)k, secondary_words);
    }

    ds_trigger_pos trigger;
    memset(&trigger, 0, sizeof(trigger));
    trigger.status = 1;
    trigger.real_pos = (uint32_t)master_trigger;
    merger.set_trigger(kMaster, trigger);
    merger.mark_end(kMaster);
    for (size_t k = 0; k < count; k++) {
        trigger.real_pos = (uint32_t)secondary_trigger[k];
        if (!secondaries[k].silent)
            merger.set_trigger(kSecondary + (ds_device_handle)k, trigger);
        merger.mark_end(kSecondary + (ds_device_handle)k);
    }

    std::vector<LogicStackingChannel> visible(count + 1);
    for (size_t a = 0; a <= count; a++) {
        visible[a].analyzer = (int)a;
        visible[a].physical_index = kDataChannel;
        visible[a].global_index = LogicStackingConfig::global_channel_index((int)a, kDataChannel);
    }

    LogicSnapshot snapshot;
    Result result;
    result.merged = merger.complete() && merger.flush_to_snapshot(&snapshot, channel_list, visible);
    result.warning = merger.report();
    result.popup = merger.warning();

    // Corrections that were applied are only logged; every other message is a problem
    QStringList problems;
    for (const QString &line : result.warning.split('\n')) {
        if (!line.isEmpty() && !line.contains("reference alignment applied") &&
            !line.contains("drift correction applied"))
            problems.append(line);
    }
    check(result.popup == problems.join('\n'),
          s.name + ": popup shows the problems only (popup: " + result.popup.toStdString() + ")");

    if (result.merged) {
        for (size_t k = 0; k < count; k++)
            result.errors.push_back(data_errors(snapshot.words(), visible.size(), k + 1));
    }

    return result;
}

int64_t max_abs_error(const Errors &errors,
                      int64_t first = std::numeric_limits<int64_t>::min(),
                      int64_t last = std::numeric_limits<int64_t>::max())
{
    int64_t worst = errors.empty() ? std::numeric_limits<int64_t>::max() : 0;
    for (const std::pair<int64_t, int64_t> &e : errors) {
        if (e.first >= first && e.first <= last)
            worst = std::max<int64_t>(worst, std::llabs(e.second));
    }
    return worst;
}

// Worst error over all secondaries
int64_t max_abs_error(const Result &r,
                      int64_t first = std::numeric_limits<int64_t>::min(),
                      int64_t last = std::numeric_limits<int64_t>::max())
{
    int64_t worst = r.errors.empty() ? std::numeric_limits<int64_t>::max() : 0;
    for (const Errors &errors : r.errors)
        worst = std::max(worst, max_abs_error(errors, first, last));
    return worst;
}

// Secondary k is analyzer A{k+2}
std::string label(size_t k)
{
    return "A" + std::to_string(k + 2);
}

double reported_ppm(const QString &warning, size_t k = 0)
{
    const QRegularExpressionMatch match =
        QRegularExpression(QString::fromStdString(label(k)) + " drift (-?[0-9.]+) ppm").match(warning);
    return match.hasMatch() ? match.captured(1).toDouble() : NAN;
}

bool mentions(const Result &r, const std::string &text)
{
    return r.warning.contains(QString::fromStdString(text));
}

std::string describe(const Scenario &s, const Result &r, const char *what)
{
    return s.name + ": " + what + " (max error " + std::to_string(max_abs_error(r)) +
           " samples; " + r.warning.toStdString() + ")";
}

// Every data edge of the secondary lines up with the master's copy
Result check_aligned(const Scenario &s, int64_t tolerance = 1)
{
    const Result r = run(s);
    check(r.merged, describe(s, r, "merge succeeds"));
    check(r.popup.isEmpty(), describe(s, r, "no popup"));
    check(max_abs_error(r) <= tolerance, describe(s, r, "data aligned over the whole capture"));
    if (s.drift) {
        const std::vector<Secondary> secondaries = s.secondaries();
        for (size_t k = 0; k < secondaries.size(); k++) {
            check(mentions(r, "drift correction applied: " + label(k)),
                  describe(s, r, ("drift correction applied to " + label(k)).c_str()));
            // The merger reports master relative to secondary
            check(std::fabs(reported_ppm(r.warning, k) + secondaries[k].ppm) < 0.2,
                  describe(s, r, ("drift estimate of " + label(k)).c_str()));
        }
    }
    return r;
}

}

extern "C" GSList* ds_get_device_channels_by_handle(ds_device_handle handle)
{
    auto it = device_channels.find(handle);
    return it != device_channels.end() ? it->second : channel_list;
}

// Captured and visible inputs, the channel model and the channel modes
void check_config()
{
    LogicStackingConfig config;
    config.enabled = true;
    config.master_handle = kMaster;
    config.secondaries.resize(2);
    config.secondaries[0].handle = kSecondary;
    config.secondaries[0].sync_channel = 4;
    config.secondaries[1].handle = kSecondary + 1;
    config.secondaries[1].sync_channel = 0;

    // Defaults match the setup before channel selection: everything but the sync inputs
    check(config.has_channel_model(), "default setup is valid");
    check(config.captured_channels(0) == 0xFFFFFFFFu && config.captured_channels(1) == 0xFFFFFFFFu,
          "all inputs captured by default");
    check(config.visible_channels(0) == 0xFFFFFFFFu, "all master inputs visible");
    check(config.visible_channels(1) == (0xFFFFFFFFu & ~(1u << 4)), "sync input hidden");
    LogicStackingConfig shown = config;
    shown.show_sync_channel = true;
    check(shown.visible_channels(1) == 0xFFFFFFFFu, "sync input shown");
    check(!config.has_same_channel_model(shown), "showing sync inputs changes the channel model");

    // Deselected sync input: still captured, hidden
    LogicStackingConfig few = config;
    few.secondaries[0].channels = (1u << 2) | (1u << 9);
    check(few.captured_channels(1) == ((1u << 2) | (1u << 9) | (1u << 4)), "sync input always captured");
    check(few.visible_channels(1) == ((1u << 2) | (1u << 9)), "only selected inputs visible");
    check(!config.has_same_channel_model(few), "selection changes the channel model");

    // Reference inputs are captured and shown while used
    LogicStackingConfig reference = few;
    reference.drift_correction_enabled = true;
    reference.master_reference_channel = 3;
    reference.secondaries[0].reference_channel = 6;
    reference.secondaries[1].reference_channel = 3;
    reference.master_channels = 0;
    check(reference.has_channel_model(), "a master with only its reference input is valid");
    check(reference.captured_channels(0) == (1u << 3), "master captures its reference input");
    check((reference.visible_channels(1) & (1u << 6)) != 0, "reference input visible");
    LogicStackingConfig no_master = reference;
    no_master.drift_correction_enabled = false;
    check(!no_master.has_channel_model(), "a master capturing nothing is invalid");

    // Fewer channels: inputs past the count are dropped, and sync or reference
    // inputs past it make the setup invalid
    LogicStackingConfig narrow = config;
    narrow.channel_count = 8;
    check(narrow.has_channel_model(), "8 channels with sync inputs D4 and D0 is valid");
    check(narrow.captured_channels(0) == 0xFFu && narrow.visible_channels(1) == (0xFFu & ~(1u << 4)),
          "8-channel mode keeps inputs 0-7");
    narrow.secondaries[0].sync_channel = 12;
    check(!narrow.has_channel_model(), "sync input outside the channel count is invalid");
    LogicStackingConfig odd = config;
    odd.channel_count = 12;
    check(!odd.has_channel_model(), "12 channels is not a channel mode");
    check(LogicStackingConfig::channel_mode_id(32) == DSL_BUFFER250x32 &&
          LogicStackingConfig::channel_mode_id(16) == DSL_BUFFER500x16 &&
          LogicStackingConfig::channel_mode_id(8) == DSL_BUFFER1000x8, "channel mode ids");

    // Per-analyzer threshold and filter don't touch the channel model
    LogicStackingConfig threshold = config;
    threshold.secondaries[1].threshold = 1.2;
    threshold.secondaries[1].filter = 1;
    check(config.has_same_channel_model(threshold), "threshold and filter keep the channel model");

    // Masks are stored as strings; JSON numbers would lose the top bit
    check(LogicStackingConfig::channels_from_string(LogicStackingConfig::channels_to_string(0xFFFFFFFFu)) == 0xFFFFFFFFu &&
          LogicStackingConfig::channels_from_string(LogicStackingConfig::channels_to_string(0)) == 0 &&
          LogicStackingConfig::channels_from_string(LogicStackingConfig::channels_to_string(0x80000001u)) == 0x80000001u,
          "channel masks round-trip");
    check(LogicStackingConfig::channels_from_string(QString()) == 0xFFFFFFFFu,
          "a missing mask selects all inputs");
}

int main()
{
    channel_list = make_channel_list(default_inputs());

    check_config();

    // Accumulated drift far exceeds the reference's edge spacing at the capture ends
    Scenario dense_bits("dense random reference, alignment and drift");
    dense_bits.ppm = 60;
    dense_bits.latency = 4;
    check_aligned(dense_bits);

    Scenario dense_clock("dense clock reference, drift only, early trigger");
    dense_clock.reference = {Clock, 250};
    dense_clock.ppm = -40;
    dense_clock.trigger_fraction = 0.1;
    dense_clock.latency = 4;
    dense_clock.manual_shift_ps = 16000; // 4 samples at 250 MHz compensate the latency
    dense_clock.align = false;
    check_aligned(dense_clock);

    Scenario both_edges("both edges, late trigger");
    both_edges.reference = {RandomGaps, 500};
    both_edges.ppm = 80;
    both_edges.trigger_fraction = 0.9;
    both_edges.latency = 6;
    both_edges.edge_mode = LogicStackingReferenceBoth;
    check_aligned(both_edges);

    Scenario sparse("pulse-per-second style reference with three edges");
    sparse.reference = {Pulses, 6000000};
    sparse.latency = 3;
    check_aligned(sparse, 2);

    Scenario glitches("glitches on the master reference");
    glitches.glitches = 2000;
    glitches.latency = 4;
    check_aligned(glitches);

    // The sync trigger can be off by more than a quarter of a dense reference's
    // edge spacing; a 250 MHz capture of a bus select line was 53 samples off
    // with a 46-sample pair window. The start offset is searched near the trigger.
    Scenario late("sync latency beyond the pair window");
    late.reference = {RandomBits, 40};
    late.latency = 35;
    check_aligned(late);

    Scenario later("sync latency of 1.2 us on a dense reference");
    later.reference = {RandomBits, 40};
    later.latency = 300;
    later.more.resize(1);
    later.more[0].ppm = -25;
    later.more[0].latency = 180;
    check_aligned(later);

    // With the trigger at the very start, the edges near it are a loop that
    // fits at several offsets; a 250 MHz capture of a game console starting
    // up was 59 samples off and fit almost as well 516 samples away
    Scenario early("early trigger on a looping reference");
    early.reference = {LoopThenBits, 40};
    early.trigger_fraction = 0.0001;
    early.latency = 59;
    check_aligned(early);

    // A fast clock lines up at dozens of offsets within the search range, all
    // equally well; only the one nearest to the trigger alignment is right
    Scenario fast_clock("fast clock reference");
    fast_clock.reference = {Clock, 37.3};
    fast_clock.latency = 4;
    check_aligned(fast_clock);

    // A faster loop puts a wrong offset (+41) nearer to the trigger alignment
    // than the right one; only following each over the capture tells them apart
    Scenario early_fast("early trigger on a fast loop");
    early_fast.reference = {LoopThenBits, 40, 100};
    early_fast.trigger_fraction = 0.0001;
    early_fast.latency = 59;
    check_aligned(early_fast);

    // A narrow pulse once per video line, as on a game console's ROM select
    // line: the pulse width is the typical gap between edges, but rising edges
    // are only paired with rising edges, a line apart. A 250 MHz capture with
    // 93-sample pulses every 15924 samples and an early trigger was 53 samples off.
    // The drift adds to the latency, so the edges never drift into line by themselves.
    Scenario lines("narrow pulses once per line, early trigger");
    lines.reference = {Pulses, 15924};
    lines.reference.width = 93;
    lines.trigger_fraction = 0.0001;
    lines.latency = 55;
    lines.ppm = -30;
    check_aligned(lines);

    // No reference edges near the trigger, dense ones later: the start offset
    // is searched at the master edges nearest to the trigger. Searched near the
    // trigger alone, a dense reference 59 samples off pairs with wrong edges.
    Scenario quiet("reference quiet around an early trigger");
    quiet.reference = {RandomBits, 40};
    quiet.reference.quiet = 400000;
    quiet.trigger_fraction = 0.0001;
    quiet.latency = 59;
    quiet.ppm = -30;
    check_aligned(quiet);

    {
        // Without drift correction the reference only aligns the trigger point;
        // 30 ppm still adds up to 0.3 samples 10000 samples away
        Scenario s("alignment only");
        s.trigger_fraction = 0.25;
        s.latency = 5;
        s.drift = false;
        const Result r = run(s);
        const int64_t trigger = (int64_t)(kSamples / 4);
        check(r.merged, describe(s, r, "merge succeeds"));
        check(mentions(r, "reference alignment applied"), describe(s, r, "alignment applied"));
        check(!mentions(r, "drift"), describe(s, r, "no drift correction"));
        check(r.popup.isEmpty(), describe(s, r, "no popup when the alignment was applied"));
        check(max_abs_error(r, trigger - 10000, trigger + 10000) <= 1,
              describe(s, r, "data aligned around the trigger"));
    }

    {
        // Two pairs 1000 samples apart give a slope too poor to extrapolate to
        // the trigger. The secondary's sample phase makes the two analyzers
        // quantize the pulse width differently.
        Scenario s("single pulse far from the trigger");
        s.reference = {SinglePulse, 1000000.25};
        s.phase = 0.5;
        s.ppm = 0;
        s.latency = 4;
        s.edge_mode = LogicStackingReferenceBoth;
        const Result r = run(s);
        check(r.merged, describe(s, r, "merge succeeds"));
        check(mentions(r, "reference alignment applied"), describe(s, r, "alignment applied"));
        check(mentions(r, "drift correction skipped for A2: not enough matching reference edges"),
              describe(s, r, "drift correction skipped"));
        check(max_abs_error(r) <= 1, describe(s, r, "data aligned over the whole capture"));
    }

    {
        Scenario s("unrelated reference signals");
        s.unrelated = true;
        const Result r = run(s);
        check(mentions(r, "reference alignment skipped for A2: reference edge timing is inconsistent"),
              describe(s, r, "alignment rejected as inconsistent"));
        check(mentions(r, "drift correction skipped for A2: reference edge timing is inconsistent"),
              describe(s, r, "drift correction rejected as inconsistent"));
        check(!mentions(r, "applied"), describe(s, r, "nothing applied"));
    }

    {
        Scenario s("reference without edges");
        s.reference = {Constant, 0};
        const Result r = run(s);
        check(mentions(r, "reference alignment skipped for A2: not enough matching reference edges"),
              describe(s, r, "alignment reports missing edges"));
        check(mentions(r, "drift correction skipped for A2: not enough matching reference edges"),
              describe(s, r, "drift correction reports missing edges"));
    }

    {
        // A secondary whose sync input never saw the master's trigger-out (a
        // miswired trigger, or the wrong analyzer chosen as master) ends
        // without data or a trigger. One warning names the wiring to check;
        // the empty buffer's reference edges and coverage add nothing.
        Scenario s("secondary that never saw the sync trigger");
        s.silent = true;
        s.sync_channel = 31;
        const Result r = run(s);
        check(r.merged, describe(s, r, "merge succeeds"));
        check(r.popup.split('\n').size() == 1, describe(s, r, "one warning"));
        check(mentions(r, "A2 sent no data: it never saw the sync trigger"),
              describe(s, r, "warning names the silent secondary"));
        check(mentions(r, "A1's trigger output is wired to A2's sync input (D31)"),
              describe(s, r, "warning names the master and the sync input"));
        check(r.warning == r.popup, describe(s, r, "nothing else logged"));
    }

    {
        // Trigger alignment only: no second warning about the missing sync trigger
        Scenario s("secondary that never saw the sync trigger, trigger alignment only");
        s.silent = true;
        s.align = false;
        s.drift = false;
        const Result r = run(s);
        check(r.merged, describe(s, r, "merge succeeds"));
        check(r.popup.split('\n').size() == 1 && mentions(r, "A2 sent no data"),
              describe(s, r, "only the no-data warning"));
        check(mentions(r, "A2's sync input (D0)"), describe(s, r, "warning names the sync input"));
    }

    {
        // The other secondaries are aligned and corrected as usual
        Scenario s("one of three secondaries never saw the sync trigger");
        s.latency = 4;
        s.more.resize(2);
        s.more[0].silent = true;
        s.more[0].sync_channel = 30;
        s.more[1].ppm = -40;
        s.more[1].latency = 5;
        const Result r = run(s);
        check(r.merged, describe(s, r, "merge succeeds"));
        check(r.popup.split('\n').size() == 1 &&
              mentions(r, "A3 sent no data") && mentions(r, "A3's sync input (D30)"),
              describe(s, r, "only A3 is reported"));
        check(mentions(r, "drift correction applied: A2") && mentions(r, "drift correction applied: A4"),
              describe(s, r, "A2 and A4 corrected"));
        check(r.errors.size() == 3 && max_abs_error(r.errors[0]) <= 1 && max_abs_error(r.errors[2]) <= 1,
              describe(s, r, "A2 and A4 aligned"));
    }

    {
        Scenario s("implausible drift");
        s.ppm = 3000;
        const Result r = run(s);
        check(!mentions(r, "drift correction applied"), describe(s, r, "drift correction not applied"));
    }

    {
        // Without a reference each secondary is aligned by its own trigger position
        Scenario s("four analyzers, trigger alignment only");
        s.ppm = 0;
        s.phase = 0;
        s.align = false;
        s.drift = false;
        s.more.resize(2);
        s.more[0].ppm = 0;
        s.more[0].phase = 0;
        s.more[1].ppm = 0;
        s.more[1].phase = 0;
        check_aligned(s, 0);
    }

    {
        // Every analyzer captures a different set of inputs; the merger must
        // find the reference and data channels in each one's interleaving
        Scenario s("four analyzers capturing different inputs");
        s.latency = 4;
        s.master_inputs = {1, kReferenceChannel, kDataChannel, 7};
        s.inputs = {0, kReferenceChannel, kDataChannel};
        s.more.resize(2);
        s.more[0].ppm = -20;
        s.more[0].latency = 6;
        s.more[0].inputs = {0, kReferenceChannel, kDataChannel, 30, 31};
        s.more[1].ppm = 50;
        s.more[1].latency = 2;
        s.more[1].inputs = {0, 2, kReferenceChannel, 4, kDataChannel};
        check_aligned(s);
    }

    // Four analyzers: every secondary has its own drift, trigger latency and
    // sample phase, and is aligned to the master on its own
    Scenario four("four analyzers, alignment and drift");
    four.ppm = 45;
    four.latency = 4;
    four.more.resize(2);
    four.more[0].ppm = -55;
    four.more[0].latency = 7;
    four.more[1].ppm = 80;
    four.more[1].latency = 2;
    four.more[1].phase = 0.25;
    check_aligned(four);

    Scenario four_drift("four analyzers, drift only with manual alignment");
    four_drift.reference = {Clock, 250};
    four_drift.align = false;
    four_drift.ppm = -35;
    four_drift.latency = 4;
    four_drift.manual_shift_ps = 16000;
    four_drift.more.resize(2);
    four_drift.more[0].ppm = 20;
    four_drift.more[0].latency = 6;
    four_drift.more[0].manual_shift_ps = 24000;
    four_drift.more[1].ppm = 65;
    four_drift.more[1].latency = 3;
    four_drift.more[1].manual_shift_ps = 12000;
    check_aligned(four_drift);

    {
        // A miswired reference on A3 must not affect A2 or A4
        Scenario s("one secondary with an unrelated reference");
        s.latency = 4;
        s.more.resize(2);
        s.more[0].unrelated = true;
        s.more[1].ppm = -40;
        s.more[1].latency = 5;
        const Result r = run(s);
        check(r.merged, describe(s, r, "merge succeeds"));
        check(mentions(r, "reference alignment skipped for A3: reference edge timing is inconsistent"),
              describe(s, r, "A3 alignment rejected"));
        check(mentions(r, "drift correction skipped for A3: reference edge timing is inconsistent"),
              describe(s, r, "A3 drift correction rejected"));
        check(mentions(r, "drift correction applied: A2") && mentions(r, "drift correction applied: A4"),
              describe(s, r, "A2 and A4 corrected"));
        check(r.errors.size() == 3 && max_abs_error(r.errors[0]) <= 1 && max_abs_error(r.errors[2]) <= 1,
              describe(s, r, "A2 and A4 aligned"));
        // Every analyzer samples the same data signal, so only A3's uncorrected
        // drift (30 ppm, about 250 samples at the capture ends) shows that its
        // columns really come from A3
        check(r.errors.size() == 3 && max_abs_error(r.errors[1]) > 50,
              describe(s, r, "A3 keeps its drift"));
    }

    {
        // Instant captures: the master records from its first sample with its
        // trigger disabled and still pulses trigger-out, so every secondary
        // reports a sync trigger as in a triggered capture. On hardware the
        // master's first sample came 12 samples (250 MHz) and 3 samples (50 MHz)
        // after the secondary's trigger. The secondaries keep 64 samples before
        // the trigger and record 1024 more than the master.
        Scenario s("instant capture with three secondaries");
        s.trigger_fraction = 0;
        s.pre_trigger = 64;
        s.extra_samples = 1024;
        s.latency = -12;
        s.more.resize(2);
        s.more[0].latency = -3;
        s.more[1].latency = 8;
        const Result r = check_aligned(s);
        check(!mentions(r, "coverage"), describe(s, r, "secondaries cover the whole capture"));
    }

    {
        Scenario s("instant capture, trigger alignment only");
        s.trigger_fraction = 0;
        s.pre_trigger = 64;
        s.extra_samples = 1024;
        s.ppm = 0;
        s.phase = 0;
        s.align = false;
        s.drift = false;
        s.more.resize(2);
        s.more[0].ppm = 0;
        s.more[0].phase = 0;
        s.more[1].ppm = 0;
        s.more[1].phase = 0;
        const Result r = check_aligned(s, 0);
        check(r.warning.isEmpty(), describe(s, r, "no warnings"));
    }

    {
        // The merge waits for every analyzer's END
        LogicStackingConfig config;
        config.enabled = true;
        config.master_handle = kMaster;
        config.secondaries.resize(2);
        config.secondaries[0].handle = kSecondary;
        config.secondaries[1].handle = kSecondary + 1;
        LogicStackingMerger merger;
        merger.reset(config, kSamples, kSamplerate);
        check(!merger.mark_end(kSecondary + 2), "END from an unknown analyzer is ignored");
        merger.mark_end(kSecondary + 1);
        merger.mark_end(kMaster);
        check(!merger.complete(), "merge waits for the remaining secondary");
        merger.mark_end(kSecondary);
        check(merger.complete(), "merge completes once every analyzer ended");
        // Stopped before the trigger: every analyzer ends without a sample
        check(!merger.has_samples(), "a capture stopped before any data has no samples");

        // Data from a secondary alone still counts, so the merge reports the missing master
        LogicStackingMerger partial;
        partial.reset(config, kSamples, kSamplerate);
        std::vector<uint64_t> words(256, 0x5555555555555555ULL);
        feed(partial, kSecondary + 1, words);
        check(partial.has_samples(), "a secondary's data counts as samples");

        LogicStackingConfig duplicate = config;
        duplicate.secondaries[1].handle = kSecondary;
        check(!duplicate.is_valid(), "the same analyzer can't be stacked twice");
        check(duplicate.has_channel_model(), "duplicate handles keep the channel model");
        check(config.has_same_channel_model(duplicate), "handles are not part of the channel model");
        LogicStackingConfig more = config;
        more.secondaries.push_back(more.secondaries[0]);
        check(!config.has_same_channel_model(more), "adding an analyzer changes the channel model");

        // A profile that saved a disabled setup must not look like a model change
        LogicStackingConfig off;
        LogicStackingConfig saved_off = more;
        saved_off.enabled = false;
        saved_off.secondaries[0].sync_channel = 5;
        check(off.has_same_channel_model(saved_off) && saved_off.has_same_channel_model(off),
              "disabled setups share the (empty) channel model");
        check(!off.has_same_channel_model(config), "enabling stacking changes the channel model");
    }

    if (failures == 0)
        std::cout << "All stacking merger tests passed\n";

    return failures == 0 ? 0 : 1;
}
