#pragma once

#include "align_types.h"

#include <complex>
#include <cstddef>
#include <vector>

namespace align
{

using FftComplex = std::complex<double>;

// Small mixed-radix FFT plan (factors 2/3/5/7) with a precomputed root table.
// MDX-Net's usual n_fft=6144 is not a power of two, so the generic radix-2 FFT
// used by room correction is not sufficient.
class FftPlan
{
public:
    explicit FftPlan(size_t n = 0);
    void reset(size_t n);
    size_t size() const { return n_; }
    // Computes DFT of `in` (length n) into `out` (length n). `scratch` must
    // have at least n elements. MATLAB-style sign: forward uses exp(-2*pi*i).
    void transform(const FftComplex *in, FftComplex *out, bool inverse,
                   std::vector<FftComplex> &scratch) const;

private:
    size_t n_ = 0;
    std::vector<FftComplex> roots_;
};

void fft_any(std::vector<FftComplex> &data, bool inverse);

} // namespace align
