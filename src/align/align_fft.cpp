#include "align_fft.h"

#include <cmath>

namespace align
{
namespace
{
constexpr double kPi = 3.14159265358979323846;

size_t smallest_factor(size_t n)
{
    static const size_t factors[] = {2, 3, 5, 7};
    for (size_t f : factors)
        if (n % f == 0)
            return f;
    return n;
}

void fft_rec(const FftComplex *in, size_t stride, FftComplex *out, size_t n,
             size_t root_step, size_t total_n, bool inverse,
             const std::vector<FftComplex> &roots, FftComplex *scratch)
{
    if (n <= 1)
    {
        if (n == 1)
            *out = *in;
        return;
    }
    const size_t p = smallest_factor(n);
    const size_t m = n / p;
    auto root_at = [&](size_t idx) -> FftComplex {
        const FftComplex r = roots[idx % total_n];
        return inverse ? FftComplex(r.real(), -r.imag()) : r;
    };
    if (p == n)
    {
        // Prime size fallback (naive DFT); not used by standard MDC models.
        for (size_t k = 0; k < n; ++k)
        {
            FftComplex sum(0.0, 0.0);
            for (size_t j = 0; j < n; ++j)
            {
                const size_t idx = (j * k * root_step) % total_n;
                sum += in[j * stride] * root_at(idx);
            }
            out[k] = sum;
        }
    }
    else
    {
        // Child transforms land in scratch[0..n). Each child reuses `out` as
        // its scratch buffer, which is safe because out is only written during
        // the final combine below.
        for (size_t r = 0; r < p; ++r)
        {
            fft_rec(in + r * stride, stride * p, scratch + r * m, m,
                    root_step * p, total_n, inverse, roots, out);
        }
        const size_t p_root_step = total_n / p;
        for (size_t k = 0; k < m; ++k)
        {
            FftComplex twiddled[8];
            for (size_t r = 0; r < p && r < 8; ++r)
            {
                const size_t tw_idx = (r * k * root_step) % total_n;
                twiddled[r] = scratch[r * m + k] * root_at(tw_idx);
            }
            for (size_t t = 0; t < p; ++t)
            {
                FftComplex sum(0.0, 0.0);
                for (size_t r = 0; r < p && r < 8; ++r)
                {
                    const size_t pf_idx = (r * t * p_root_step) % total_n;
                    sum += twiddled[r] * root_at(pf_idx);
                }
                out[k + t * m] = sum;
            }
        }
    }
    if (inverse && root_step == 1)
    {
        const double inv_n = 1.0 / (double)n;
        for (size_t k = 0; k < n; ++k)
            out[k] *= inv_n;
    }
}
} // namespace

FftPlan::FftPlan(size_t n)
{
    if (n > 0)
        reset(n);
}

void FftPlan::reset(size_t n)
{
    n_ = n;
    roots_.resize(n);
    for (size_t k = 0; k < n; ++k)
    {
        const double ang = -2.0 * kPi * (double)k / (double)n;
        roots_[k] = FftComplex(std::cos(ang), std::sin(ang));
    }
}

void FftPlan::transform(const FftComplex *in, FftComplex *out, bool inverse,
                        std::vector<FftComplex> &scratch) const
{
    if (n_ == 0)
        return;
    if (scratch.size() < n_)
        scratch.resize(n_);
    fft_rec(in, 1, out, n_, 1, n_, inverse, roots_, scratch.data());
}

void fft_any(std::vector<FftComplex> &data, bool inverse)
{
    if (data.size() <= 1)
        return;
    FftPlan plan(data.size());
    std::vector<FftComplex> out(data.size());
    std::vector<FftComplex> scratch(data.size());
    plan.transform(data.data(), out.data(), inverse, scratch);
    data.swap(out);
}

} // namespace align
