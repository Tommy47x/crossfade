#include "align_ctc.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace align
{
namespace
{
constexpr float kNegInf = -std::numeric_limits<float>::infinity();

float log_add_exp(float a, float b)
{
    if (!std::isfinite(a))
        return b;
    if (!std::isfinite(b))
        return a;
    if (a < b)
        std::swap(a, b);
    return a + std::log1p(std::exp(b - a));
}
} // namespace

void log_softmax_inplace(std::vector<float> &values)
{
    if (values.empty())
        return;
    float max_v = values[0];
    for (float v : values)
        max_v = std::max(max_v, v);
    double sum = 0.0;
    for (float v : values)
        sum += std::exp((double)v - (double)max_v);
    if (!(sum > 0.0) || !std::isfinite(sum))
        return;
    const float log_denom = max_v + (float)std::log(sum);
    for (float &v : values)
        v -= log_denom;
}

int ctc_min_frames(const std::vector<int> &tokens)
{
    if (tokens.empty())
        return 0;
    int need = (int)tokens.size();
    for (size_t i = 1; i < tokens.size(); ++i)
        if (tokens[i] == tokens[i - 1])
            ++need;
    return need;
}

bool ctc_forced_align(const std::vector<std::vector<float>> &log_probs,
                      const std::vector<double> &frame_centers,
                      double frame_dur_sec,
                      const std::vector<int> &tokens,
                      int blank_id,
                      int star_id,
                      std::vector<double> &token_start_sec,
                      std::vector<double> &token_end_sec,
                      std::string &error)
{
    token_start_sec.clear();
    token_end_sec.clear();
    error.clear();
    const int T = (int)log_probs.size();
    if ((int)frame_centers.size() != T)
    {
        error = "CTC frame count mismatch";
        return false;
    }
    if (tokens.empty())
        return true;
    if (T <= 0)
    {
        error = "No audio frames to align";
        return false;
    }
    if (!(frame_dur_sec > 0.0) || !std::isfinite(frame_dur_sec))
    {
        error = "Invalid CTC frame duration";
        return false;
    }
    const int V = (int)log_probs[0].size();
    if (V <= 0 || blank_id < 0 || blank_id >= V)
    {
        error = "Invalid CTC vocabulary/blank id";
        return false;
    }
    if (star_id >= V)
        star_id = -1;
    for (int t = 0; t < T; ++t)
    {
        if ((int)log_probs[(size_t)t].size() != V)
        {
            error = "Inconsistent CTC vocabulary size across frames";
            return false;
        }
        for (float v : log_probs[(size_t)t])
        {
            if (!std::isfinite(v))
            {
                error = "CTC emissions contain NaN or infinity";
                return false;
            }
        }
        if (!std::isfinite(frame_centers[(size_t)t]))
        {
            error = "CTC frame time is not finite";
            return false;
        }
    }
    for (int id : tokens)
    {
        if (id < 0 || id >= V)
        {
            error = "Target token id is outside the model vocabulary";
            return false;
        }
    }
    if (T < ctc_min_frames(tokens))
    {
        error = "Lyrics are too long for the aligned audio window";
        return false;
    }

    const int L = (int)tokens.size();
    const int S = 2 * L + 1;
    std::vector<int> state_token((size_t)S, -1);
    for (int i = 0; i < L; ++i)
        state_token[(size_t)(2 * i + 1)] = tokens[(size_t)i];

    auto emission = [&](int t, int state) -> float {
        const std::vector<float> &lp = log_probs[(size_t)t];
        if ((state & 1) == 0)
        {
            float v = lp[(size_t)blank_id];
            if (star_id >= 0 && star_id != blank_id)
                v = log_add_exp(v, lp[(size_t)star_id]);
            return v;
        }
        return lp[(size_t)state_token[(size_t)state]];
    };

    std::vector<float> prev((size_t)S, kNegInf), cur((size_t)S, kNegInf);
    // Store one byte per (frame,state): 0=same, 1=state-1, 2=state-2.
    std::vector<unsigned char> back((size_t)T * (size_t)S, 0);

    prev[0] = emission(0, 0);
    if (S > 1)
        prev[1] = emission(0, 1);

    for (int t = 1; t < T; ++t)
    {
        std::fill(cur.begin(), cur.end(), kNegInf);
        for (int s = 0; s < S; ++s)
        {
            const float em = emission(t, s);
            if (!std::isfinite(em))
                continue;
            float best = prev[(size_t)s];
            unsigned char from = 0;
            if (s > 0 && prev[(size_t)(s - 1)] > best)
            {
                best = prev[(size_t)(s - 1)];
                from = 1;
            }
            if ((s & 1) != 0 && s >= 3)
            {
                const int k = (s - 1) / 2;
                if (tokens[(size_t)k] != tokens[(size_t)(k - 1)] &&
                    prev[(size_t)(s - 2)] > best)
                {
                    best = prev[(size_t)(s - 2)];
                    from = 2;
                }
            }
            if (std::isfinite(best))
            {
                cur[(size_t)s] = best + em;
                back[(size_t)t * (size_t)S + (size_t)s] = from;
            }
        }
        prev.swap(cur);
    }

    int end_state = S - 1;
    float end_score = prev[(size_t)end_state];
    if (S >= 2 && prev[(size_t)(S - 2)] > end_score)
    {
        end_state = S - 2;
        end_score = prev[(size_t)(S - 2)];
    }
    if (!std::isfinite(end_score))
    {
        error = "No valid CTC alignment path (degenerate emissions)";
        return false;
    }

    std::vector<int> state_path((size_t)T, 0);
    int state = end_state;
    for (int t = T - 1; t >= 0; --t)
    {
        state_path[(size_t)t] = state;
        if (t == 0)
            break;
        const unsigned char from = back[(size_t)t * (size_t)S + (size_t)state];
        if (from == 1)
            --state;
        else if (from == 2)
            state -= 2;
        if (state < 0)
            state = 0;
    }

    std::vector<int> first_frame((size_t)L, -1);
    std::vector<int> last_frame((size_t)L, -1);
    for (int t = 0; t < T; ++t)
    {
        const int s = state_path[(size_t)t];
        if ((s & 1) == 0)
            continue;
        const int k = (s - 1) / 2;
        if (k < 0 || k >= L)
            continue;
        if (first_frame[(size_t)k] < 0)
            first_frame[(size_t)k] = t;
        last_frame[(size_t)k] = t;
    }
    for (int k = 0; k < L; ++k)
    {
        if (first_frame[(size_t)k] < 0)
        {
            error = "CTC alignment skipped part of the lyric text";
            return false;
        }
    }

    token_start_sec.resize((size_t)L);
    token_end_sec.resize((size_t)L);
    for (int k = 0; k < L; ++k)
    {
        const double f0 = (double)first_frame[(size_t)k];
        const double f1 = (double)last_frame[(size_t)k];
        double start = frame_centers[(size_t)f0] - frame_dur_sec * 0.5;
        double end = frame_centers[(size_t)f1] + frame_dur_sec * 0.5;
        if (start < 0.0)
            start = 0.0;
        if (end <= start)
            end = start + frame_dur_sec;
        token_start_sec[(size_t)k] = start;
        token_end_sec[(size_t)k] = end;
    }
    return true;
}

} // namespace align
