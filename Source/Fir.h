// Copyright (c) 2024 yg331. GPL-3.0
// Adapted from JS Inflator. Fixed stereo storage, no VST SDK dependencies.
#pragma once
#include <cmath>
#include <cstring>
namespace yg331 {
static constexpr int maxTap = 512;

class Kaiser {
public:
    static inline double Ino(double x)
    {
        double d = 0, ds = 1, s = 1;
        do
        {
            d += 2;
            ds *= x * x / (d * d);
            s += ds;
        } while (ds > s * 1e-6);
        return s;
    }

    static void calcFilter(double Fs, double Fa, double Fb, int M, double Att, double* dest)
    {
        // Kaiser windowed FIR filter "DIGITAL SIGNAL PROCESSING, II" IEEE Press pp 123-126.

        int Np = (M - 1) / 2;
        double A[maxTap] = { 0, };
        double Alpha; //actually, Beta. This Alpha is multiplied by pi.
        double Inoalpha;

        A[0] = 2 * (Fb - Fa) / Fs;

        for (int j = 1; j <= Np; j++)
            A[j] = (sin(2.0 * j * 3.14159265358979323846 * Fb / Fs) - sin(2.0 * j * 3.14159265358979323846 * Fa / Fs)) / (j * 3.14159265358979323846);

        if (Att < 21.0)
            Alpha = 0;
        else if (Att > 50.0)
            Alpha = 0.1102 * (Att - 8.7);
        else
            Alpha = 0.5842 * pow((Att - 21), 0.4) + 0.07886 * (Att - 21);

        Inoalpha = Ino(Alpha);

        for (int j = 0; j <= Np; j++)
        {
            dest[Np + j] = A[j] * Ino(Alpha * std::sqrt(1.0 - (static_cast<double>(j * j) / static_cast<double>(Np * Np)))) / Inoalpha;
        }
        dest[Np + Np] = A[Np] * Ino(0.0) / Inoalpha; // ARM with optimizer level O3 returns NaN == sqrt(1.0 - n/n), while x64 does not...
        for (int j = 0; j < Np; j++)
        {
            dest[j] = dest[M - 1 - j];
        }

    }
};

// Buffers ------------------------------------------------------------------
typedef struct _Flt {
    alignas(16) double coef[maxTap] = { 0, };
    alignas(16) double buff[maxTap] = { 0, };
    int TAP_SIZE = 0;
    int TAP_HALF = 0;
    int TAP_HALF_HALF = 0;
    int TAP_CONDITION = 0;
    int START = 0;
} Flt;

class Fir {
public:
    Fir() {
        for(int channel=0;channel<2;++channel) {
            Kaiser::calcFilter(96000.0,  0.0, 24000.0, upTap_21, 100.0, upSample_21[channel].coef); //
            Kaiser::calcFilter(96000.0,  0.0, 24000.0, upTap_41, 100.0, upSample_41[channel].coef); //
            Kaiser::calcFilter(192000.0, 0.0, 48000.0, upTap_42, 100.0, upSample_42[channel].coef);
            Kaiser::calcFilter(96000.0,  0.0, 24000.0, upTap_81, 100.0, upSample_81[channel].coef); //
            Kaiser::calcFilter(192000.0, 0.0, 48000.0, upTap_82, 100.0, upSample_82[channel].coef);
            Kaiser::calcFilter(384000.0, 0.0, 96000.0, upTap_83, 100.0, upSample_83[channel].coef);

            Kaiser::calcFilter(96000.0,  0.0, 24000.0, dnTap_21, 100.0, dnSample_21[channel].coef); //
            Kaiser::calcFilter(96000.0,  0.0, 24000.0, dnTap_41, 100.0, dnSample_41[channel].coef); //
            Kaiser::calcFilter(192000.0, 0.0, 48000.0, dnTap_42, 100.0, dnSample_42[channel].coef);
            Kaiser::calcFilter(96000.0,  0.0, 24000.0, dnTap_81, 100.0, dnSample_81[channel].coef); //
            Kaiser::calcFilter(192000.0, 0.0, 48000.0, dnTap_82, 100.0, dnSample_82[channel].coef);
            Kaiser::calcFilter(384000.0, 0.0, 96000.0, dnTap_83, 100.0, dnSample_83[channel].coef);

            for (int i = 0; i < upTap_21; i++) upSample_21[channel].coef[i] *= 2.0;
            for (int i = 0; i < upTap_41; i++) upSample_41[channel].coef[i] *= 2.0;
            for (int i = 0; i < upTap_42; i++) upSample_42[channel].coef[i] *= 2.0;
            for (int i = 0; i < upTap_81; i++) upSample_81[channel].coef[i] *= 2.0;
            for (int i = 0; i < upTap_82; i++) upSample_82[channel].coef[i] *= 2.0;
            for (int i = 0; i < upTap_83; i++) upSample_83[channel].coef[i] *= 2.0;


#define FLT_SET(filter, tap_size) \
filter[channel].TAP_SIZE = tap_size; \
filter[channel].TAP_HALF = tap_size / 2; \
filter[channel].TAP_HALF_HALF = filter[channel].TAP_HALF / 2; \
filter[channel].TAP_CONDITION = tap_size % 4; \
if (filter[channel].TAP_CONDITION == 1) \
{ \
    /* 0 == coef[0], coef[2], coef[4], coef[6], ... */ \
    filter[channel].START = 1; \
} \
else if (filter[channel].TAP_CONDITION == 3) \
{ \
    /* 0 == coef[1], coef[3], coef[5], coef[7], ... */ \
    filter[channel].START = 0; \
} \

            FLT_SET(upSample_21, upTap_21);
            FLT_SET(upSample_41, upTap_41);
            FLT_SET(upSample_42, upTap_42);
            FLT_SET(upSample_81, upTap_81);
            FLT_SET(upSample_82, upTap_82);
            FLT_SET(upSample_83, upTap_83);

            FLT_SET(dnSample_21, dnTap_21);
            FLT_SET(dnSample_41, dnTap_41);
            FLT_SET(dnSample_42, dnTap_42);
            FLT_SET(dnSample_81, dnTap_81);
            FLT_SET(dnSample_82, dnTap_82);
            FLT_SET(dnSample_83, dnTap_83);

#undef FLT_SET
        }
    }
    void clear() {
        for(auto* filters : {upSample_21,upSample_41,upSample_42,upSample_81,upSample_82,upSample_83,
                             dnSample_21,dnSample_41,dnSample_42,dnSample_81,dnSample_82,dnSample_83})
            for(int c=0;c<2;++c) std::memset(filters[c].buff,0,sizeof(filters[c].buff));
    }
    Flt upSample_21[2]{};
    Flt upSample_41[2]{};
    Flt upSample_42[2]{};
    Flt upSample_81[2]{};
    Flt upSample_82[2]{};
    Flt upSample_83[2]{};

    Flt dnSample_21[2]{};
    Flt dnSample_41[2]{};
    Flt dnSample_42[2]{};
    Flt dnSample_81[2]{};
    Flt dnSample_82[2]{};
    Flt dnSample_83[2]{};

    static constexpr int upTap_21 = 85;
    static constexpr int upTap_41 = 83;
    static constexpr int upTap_42 = 31;
    static constexpr int upTap_81 = 87;
    static constexpr int upTap_82 = 33;
    static constexpr int upTap_83 = 21;

    static constexpr int dnTap_21 = 113;
    static constexpr int dnTap_41 = 113;
    static constexpr int dnTap_42 = 31;
    static constexpr int dnTap_81 = 113;
    static constexpr int dnTap_82 = 33;
    static constexpr int dnTap_83 = 21;

    /// Fir Linear Oversamplers
    void HB_upsample(Flt* filter, double* out)
    {
        // half-band
        double acc = 0.0;
        for (int coef = filter->START, buff = 0; coef < filter->TAP_HALF; coef += 2, buff++)
        {
            acc += filter->coef[coef] * (filter->buff[buff] + filter->buff[filter->TAP_HALF - buff - filter->START]);
        }

        double acc_1 = 0.0;
        double acc_2 = 0.0;
        if (filter->TAP_CONDITION == 1)
        {
            acc_1 = filter->coef[filter->TAP_HALF] * filter->buff[filter->TAP_HALF_HALF];
            acc_2 = acc;
        }
        else // if (filter->TAP_CONDITION == 3)
        {
            acc_1 = acc;
            acc_2 = filter->coef[filter->TAP_HALF] *  filter->buff[filter->TAP_HALF_HALF];
        }

        *(out  ) = acc_1;
        *(out+1) = acc_2;
    }
    void HB_dnsample(Flt* filter, double* out)
    {
        // half-band
        double acc = 0.0;
        int TAP_SIZE_1 = filter->TAP_SIZE - 1;
        for (int i = filter->START; i < filter->TAP_HALF; i+=2) // buffer + 2 is offset
        {
            acc += filter->coef[i] * (filter->buff[2 + i] + filter->buff[2 + TAP_SIZE_1 - i]);
        }
        acc += filter->coef[filter->TAP_HALF] * filter->buff[2 + filter->TAP_HALF];
        *out = acc;
    }

    // 1 in 2 out
    void Fir_x2_up(double* in, double* out, int channel)
    {
        static constexpr size_t upTap_21_size = sizeof(double) * (upTap_21 - 1) / 2;
        memmove(upSample_21[channel].buff + 1, upSample_21[channel].buff, upTap_21_size);
        upSample_21[channel].buff[0] = *in;
        HB_upsample(&upSample_21[channel], out);

        return;
    }
    // 1 in 4 out
    void Fir_x4_up(double* in, double* out, int channel)
    {
        double inter_41[2];
        static constexpr size_t  upTap_41_size = sizeof(double) * (upTap_41 - 1) / 2;
        memmove(upSample_41[channel].buff + 1, upSample_41[channel].buff, upTap_41_size);
        upSample_41[channel].buff[0] = *in;
        HB_upsample(&upSample_41[channel], &inter_41[0]);

        static constexpr size_t upTap_42_size = sizeof(double) * (upTap_42 - 1) / 2;
        memmove(upSample_42[channel].buff + 1, upSample_42[channel].buff, upTap_42_size);
        upSample_42[channel].buff[0] = inter_41[0];
        HB_upsample(&upSample_42[channel], &out[0]);

        memmove(upSample_42[channel].buff + 1, upSample_42[channel].buff, upTap_42_size);
        upSample_42[channel].buff[0] = inter_41[1];
        HB_upsample(&upSample_42[channel], &out[2]);

        return;
    }
    // 1 in 8 out
    void Fir_x8_up(double* in, double* out, int channel)
    {
        double inter_81[2];
        static constexpr size_t upTap_81_size = sizeof(double) * (upTap_81 - 1) / 2;
        memmove(upSample_81[channel].buff + 1, upSample_81[channel].buff, upTap_81_size);
        upSample_81[channel].buff[0] = *in;
        HB_upsample(&upSample_81[channel], &inter_81[0]);

        double inter_82[4];
        static constexpr size_t upTap_82_size = sizeof(double) * (upTap_82 - 1) / 2;
        memmove(upSample_82[channel].buff + 1, upSample_82[channel].buff, upTap_82_size);
        upSample_82[channel].buff[0] = inter_81[0];
        HB_upsample(&upSample_82[channel], &inter_82[0]);

        memmove(upSample_82[channel].buff + 1, upSample_82[channel].buff, upTap_82_size);
        upSample_82[channel].buff[0] = inter_81[1];
        HB_upsample(&upSample_82[channel], &inter_82[2]);

        static constexpr size_t upTap_83_size = sizeof(double) * (upTap_83 - 1) / 2;
        memmove(upSample_83[channel].buff + 1, upSample_83[channel].buff, upTap_83_size);
        upSample_83[channel].buff[0] = inter_82[0];
        HB_upsample(&upSample_83[channel], &out[0]);

        memmove(upSample_83[channel].buff + 1, upSample_83[channel].buff, upTap_83_size);
        upSample_83[channel].buff[0] = inter_82[1];
        HB_upsample(&upSample_83[channel], &out[2]);

        memmove(upSample_83[channel].buff + 1, upSample_83[channel].buff, upTap_83_size);
        upSample_83[channel].buff[0] = inter_82[2];
        HB_upsample(&upSample_83[channel], &out[4]);

        memmove(upSample_83[channel].buff + 1, upSample_83[channel].buff, upTap_83_size);
        upSample_83[channel].buff[0] = inter_82[3];
        HB_upsample(&upSample_83[channel], &out[6]);

        return;
    }


    // 2 in 1 out
    void Fir_x2_dn(double* in, double* out, int channel)
    {
        static constexpr size_t dnTap_21_size = sizeof(double) * (dnTap_21 - 2);
        memmove(dnSample_21[channel].buff + 3, dnSample_21[channel].buff + 1, dnTap_21_size);
        dnSample_21[channel].buff[2] = in[0];
        dnSample_21[channel].buff[1] = in[1];
        HB_dnsample(&dnSample_21[channel], out);

        return;
    }
    // 4 in 1 out
    void Fir_x4_dn(double* in, double* out, int channel)
    {
        double inter_42[2];
        static constexpr size_t dnTap_42_size = sizeof(double) * (dnTap_42 - 2);
        memmove(dnSample_42[channel].buff + 3, dnSample_42[channel].buff + 1, dnTap_42_size);
        dnSample_42[channel].buff[2] = in[0];
        dnSample_42[channel].buff[1] = in[1];
        HB_dnsample(&dnSample_42[channel], &inter_42[0]);

        memmove(dnSample_42[channel].buff + 3, dnSample_42[channel].buff + 1, dnTap_42_size);
        dnSample_42[channel].buff[2] = in[2];
        dnSample_42[channel].buff[1] = in[3];
        HB_dnsample(&dnSample_42[channel], &inter_42[1]);

        const size_t dnTap_41_size = sizeof(double) * (dnTap_41-2);
        memmove(dnSample_41[channel].buff + 3, dnSample_41[channel].buff + 1, dnTap_41_size);
        dnSample_41[channel].buff[2] = inter_42[0];
        dnSample_41[channel].buff[1] = inter_42[1];
        HB_dnsample(&dnSample_41[channel], out);

        return;
    }
    // 8 in 1 out
    void Fir_x8_dn(double* in, double* out, int channel)
    {
        double inter_83[4];
        static constexpr size_t dnTap_83_size = sizeof(double) * (dnTap_83-2);
        memmove(dnSample_83[channel].buff + 3, dnSample_83[channel].buff + 1, dnTap_83_size);
        dnSample_83[channel].buff[2] = in[0];
        dnSample_83[channel].buff[1] = in[1];
        HB_dnsample(&dnSample_83[channel], &inter_83[0]);

        memmove(dnSample_83[channel].buff + 3, dnSample_83[channel].buff + 1, dnTap_83_size);
        dnSample_83[channel].buff[2] = in[2];
        dnSample_83[channel].buff[1] = in[3];
        HB_dnsample(&dnSample_83[channel], &inter_83[1]);

        memmove(dnSample_83[channel].buff + 3, dnSample_83[channel].buff + 1, dnTap_83_size);
        dnSample_83[channel].buff[2] = in[4];
        dnSample_83[channel].buff[1] = in[5];
        HB_dnsample(&dnSample_83[channel], &inter_83[2]);

        memmove(dnSample_83[channel].buff + 3, dnSample_83[channel].buff + 1, dnTap_83_size);
        dnSample_83[channel].buff[2] = in[6];
        dnSample_83[channel].buff[1] = in[7];
        HB_dnsample(&dnSample_83[channel], &inter_83[3]);

        double inter_82[2];
        static constexpr size_t dnTap_82_size = sizeof(double) * (dnTap_82-2);
        memmove(dnSample_82[channel].buff + 3, dnSample_82[channel].buff + 1, dnTap_82_size);
        dnSample_82[channel].buff[2] = inter_83[0];
        dnSample_82[channel].buff[1] = inter_83[1];
        HB_dnsample(&dnSample_82[channel], &inter_82[0]);

        memmove(dnSample_82[channel].buff + 3, dnSample_82[channel].buff + 1, dnTap_82_size);
        dnSample_82[channel].buff[2] = inter_83[2];
        dnSample_82[channel].buff[1] = inter_83[3];
        HB_dnsample(&dnSample_82[channel], &inter_82[1]);

        static constexpr size_t dnTap_81_size = sizeof(double) * (dnTap_81-2);
        memmove(dnSample_81[channel].buff + 3, dnSample_81[channel].buff + 1, dnTap_81_size);
        dnSample_81[channel].buff[2] = inter_82[0];
        dnSample_81[channel].buff[1] = inter_82[1];
        HB_dnsample(&dnSample_81[channel], out);

        return;
    }

};
} // namespace yg331
