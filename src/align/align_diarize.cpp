#include "align_diarize.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

#ifdef CROSSFADE_ENABLE_VOICE_DIARIZATION

namespace align
{
namespace
{
struct Feature
{
    double e = 0.0;
    double zcr = 0.0;
    double slope = 0.0;
    double low = 0.0;
    double high = 0.0;
};

Feature extract_feature(const std::vector<float> &samples, int sr, int start, int end)
{
    Feature f;
    if (end <= start)
        return f;
    double energy = 0.0;
    double diff = 0.0;
    double zc = 0.0;
    double low = 0.0;
    double high = 0.0;
    float prev = 0.0f;
    float low_pass = 0.0f;
    for (int i = start; i < end; ++i)
    {
        const float s = samples[(size_t)i];
        energy += (double)s * s;
        if (i > start)
        {
            const double d = (double)s - (double)prev;
            diff += d * d;
            if ((s >= 0.0f) != (prev >= 0.0f))
                zc += 1.0;
        }
        low_pass += 0.08f * (s - low_pass);
        low += (double)low_pass * low_pass;
        const double hp = (double)s - (double)low_pass;
        high += hp * hp;
        prev = s;
    }
    const double n = (double)std::max(1, end - start);
    f.e = std::sqrt(energy / n);
    f.zcr = zc / n;
    f.slope = std::sqrt(diff / n) / (f.e + 1e-6);
    f.low = low / n;
    f.high = high / n;
    return f;
}

double dist2(const Feature &a, const Feature &b)
{
    auto dn = [](double x, double s) { return x / s; };
    const double de = dn(a.e - b.e, 0.12);
    const double dz = dn(a.zcr - b.zcr, 0.10);
    const double ds = dn(a.slope - b.slope, 0.5);
    const double dl = dn(a.low - b.low, 0.04);
    const double dh = dn(a.high - b.high, 0.04);
    return de * de + dz * dz + ds * ds + dl * dl + dh * dh;
}

Feature centroid(const std::vector<Feature> &feats, const std::vector<int> &members)
{
    Feature c;
    if (members.empty())
        return c;
    for (int idx : members)
    {
        c.e += feats[(size_t)idx].e;
        c.zcr += feats[(size_t)idx].zcr;
        c.slope += feats[(size_t)idx].slope;
        c.low += feats[(size_t)idx].low;
        c.high += feats[(size_t)idx].high;
    }
    const double inv = 1.0 / (double)members.size();
    c.e *= inv;
    c.zcr *= inv;
    c.slope *= inv;
    c.low *= inv;
    c.high *= inv;
    return c;
}
} // namespace

bool diarization_enabled_in_build()
{
    return true;
}

bool run_line_diarization(const std::vector<float> &lead_16k,
                          const std::vector<int> &line_start_ms,
                          const std::vector<int> &line_end_ms,
                          int num_speakers_hint,
                          std::vector<std::string> &out_voice_ids,
                          std::string &error)
{
    error.clear();
    out_voice_ids.assign(line_start_ms.size(), std::string());
    if (lead_16k.empty() || line_start_ms.empty())
        return true;
    const int sr = 16000;
    std::vector<int> valid;
    std::vector<Feature> feats;
    for (size_t i = 0; i < line_start_ms.size(); ++i)
    {
        const int s = std::max(0, line_start_ms[i]);
        const int e = std::min((int)lead_16k.size(), line_end_ms[i]);
        if (e - s < 1000 * sr / 1000 || (e - s) < sr)
            continue; // skip very short ad-libs (< 1.0 s)
        valid.push_back((int)i);
        feats.push_back(extract_feature(lead_16k, sr, s, e));
    }
    if (valid.empty())
        return true;
    int k = num_speakers_hint;
    if (k <= 0)
    {
        // Deterministic conservative auto: 2 voices if the material is long
        // enough to show distinct timbre, otherwise one.
        k = valid.size() >= 3 ? 2 : 1;
    }
    k = std::clamp(k, 1, 3);
    k = std::min(k, (int)valid.size());
    std::vector<int> assign(feats.size(), 0);
    if (k > 1)
    {
        // Initialize centers deterministically: first point and farthest point
        // (then farthest-point for a third).
        std::vector<int> center_idx;
        center_idx.push_back(0);
        while ((int)center_idx.size() < k)
        {
            int best = -1;
            double best_d = -1.0;
            for (int i = 0; i < (int)feats.size(); ++i)
            {
                double dmin = std::numeric_limits<double>::max();
                for (int c : center_idx)
                    dmin = std::min(dmin, dist2(feats[(size_t)i], feats[(size_t)c]));
                if (dmin > best_d)
                {
                    best_d = dmin;
                    best = i;
                }
            }
            if (best < 0)
                break;
            center_idx.push_back(best);
        }
        k = (int)center_idx.size();
        std::vector<Feature> centers;
        for (int idx : center_idx)
            centers.push_back(feats[(size_t)idx]);
        for (int iter = 0; iter < 8; ++iter)
        {
            std::vector<std::vector<int>> groups((size_t)k);
            for (int i = 0; i < (int)feats.size(); ++i)
            {
                int best = 0;
                double best_d = std::numeric_limits<double>::max();
                for (int c = 0; c < k; ++c)
                {
                    const double d = dist2(feats[(size_t)i], centers[(size_t)c]);
                    if (d < best_d)
                    {
                        best_d = d;
                        best = c;
                    }
                }
                assign[(size_t)i] = best;
                groups[(size_t)best].push_back(i);
            }
            bool changed = false;
            for (int c = 0; c < k; ++c)
            {
                if (groups[(size_t)c].empty())
                    continue;
                Feature nc = centroid(feats, groups[(size_t)c]);
                if (dist2(nc, centers[(size_t)c]) > 1e-9)
                    changed = true;
                centers[(size_t)c] = nc;
            }
            if (!changed)
                break;
        }
    }
    // Order labels by first sung line so v1 is the first voice heard.
    std::vector<int> cluster_to_voice((size_t)k, -1);
    int next_voice = 1;
    for (int idx : assign)
    {
        if (cluster_to_voice[(size_t)idx] < 0)
            cluster_to_voice[(size_t)idx] = next_voice++;
    }
    for (size_t fi = 0; fi < valid.size(); ++fi)
    {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "v%d", cluster_to_voice[(size_t)assign[fi]]);
        out_voice_ids[(size_t)valid[fi]] = buf;
    }
    return true;
}
} // namespace align

#else

namespace align
{
bool diarization_enabled_in_build()
{
    return false;
}

bool run_line_diarization(const std::vector<float> &, const std::vector<int> &,
                          const std::vector<int> &, int,
                          std::vector<std::string> &, std::string &)
{
    return false;
}
} // namespace align

#endif
