// Adapted from JS Inflator, copyright (c) 2024 yg331. GPL-3.0
#pragma once
#include <algorithm>
#include <array>
#include <memory>
#include "Fir.h"
#include "../third_party/r8brain/CDSPResampler.h"

struct Shape {
    explicit Shape(double curve) : a(1.5+curve), b(-2*curve), c(curve-.5),
        d(.0625-curve*.25+curve*curve*.25) {}
    double operator()(double x) const {
        const double s=std::abs(x), s2=s*s, s3=s2*s;
        const double y=s>=2 ? 0 : s>1 ? 2*s-s2 :
            a*s+b*s2+c*s3-d*(s2-2*s3+s2*s2);
        return x>0 ? y : -y;
    }
    double a,b,c,d;
};

class Inflator {
public:
    struct Split {
        double low=0,high=0,gain=1,l=0,h=0;
        void reset(double rate) {
            l=h=0;
            const auto coef=[rate](double f){return .5*std::tan(3.141592653589793*(f/rate-.25))+.5;};
            low=coef(240); high=coef(2400);
            gain=high*(1-low)/(high-low);
        }
        double process(double x,const Shape& shape) {
            const double lo=l+low*(x-l), hi=(1-high)*h+high*x;
            l=2*lo-l; h=2*hi-h;
            return shape(lo)+shape((hi-lo)*gain)*(1/gain)+shape(x-hi);
        }
    };
private:
    struct Channel {
        using Resampler=r8b::CDSPResampler24;
        std::unique_ptr<Resampler> up[3],down[3];
        Split split;
        std::array<double,3466> dry{},original{};
        int pos=0;
        Channel() {
            for(int i=0;i<3;++i) {
                const int n=2<<i;
                const double width=2.+.1*i;
                up[i]=std::make_unique<Resampler>(1,n,n,width);
                down[i]=std::make_unique<Resampler>(n,1,n,width);
            }
        }
    } channels[2];
    yg331::Fir fir;
    int mode=-1;
    double rate=44100;
public:
    Shape shape{0};
    double input=1,output=1,effect=0;
    bool clip=false,split=false,enabled=true;
    int latency=0;
    void prepare(double sr) { rate=sr; mode=-1; }
    void configure(int os,bool maxPhase) {
        const int next=os==0?0:os+(maxPhase?3:0);
        if(next==mode) return;
        mode=next;
        constexpr int delays[]{0,49,56,60,3388,3431,3465};
        latency=delays[mode];
        fir.clear();
        for(auto& ch:channels) {
            ch.split.reset(rate*(1<<os));
            ch.pos=0; ch.dry.fill(0); ch.original.fill(0);
            if(mode>3) { ch.up[mode-4]->clear(); ch.down[mode-4]->clear(); }
        }
    }
    // Return the aligned original independently of the driven dry mix.
    double tick(int channel,double sample,double& original) {
        auto& ch=channels[channel];
        const double limit=clip?1.:2.;
        double x=std::clamp(sample*input,-limit,limit);
        const auto pos=static_cast<size_t>(ch.pos);
        ch.original[pos]=sample; ch.dry[pos]=x;
        if(++ch.pos>latency) ch.pos=0;
        original=ch.original[static_cast<size_t>(ch.pos)];
        const double dry=ch.dry[static_cast<size_t>(ch.pos)];
        double buf[8]{},*data=buf;
        int n=1;
        switch(mode) {
            case 0: buf[0]=x; break;
            case 1: fir.Fir_x2_up(&x,buf,channel); n=2; break;
            case 2: fir.Fir_x4_up(&x,buf,channel); n=4; break;
            case 3: fir.Fir_x8_up(&x,buf,channel); n=8; break;
            default: n=ch.up[mode-4]->process(&x,1,data); break;
        }
        if(enabled) for(int i=0;i<n;++i) {
            const double y=split?ch.split.process(data[i],shape):shape(data[i]);
            data[i]=clip?std::clamp(y,-1.,1.):y;
        }
        double wet=0;
        switch(mode) {
            case 0: wet=buf[0]; break;
            case 1: fir.Fir_x2_dn(buf,&wet,channel); break;
            case 2: fir.Fir_x4_dn(buf,&wet,channel); break;
            case 3: fir.Fir_x8_dn(buf,&wet,channel); break;
            default:
                double* out=nullptr;
                if(n>0 && ch.down[mode-4]->process(data,n,out)>0) wet=*out;
        }
        return (dry*(1-effect)+wet*effect)*output;
    }
};
