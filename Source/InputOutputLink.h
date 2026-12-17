#pragma once
#include <algorithm>

// Input spans 24 dB and output spans 12 dB.
class InputOutputLink {
public:
    void reset(float input,float output) { sum=2*input+output; }
    float outputFor(float input) const { return std::clamp(sum-2*input,0.f,1.f); }
private:
    float sum=2;
};
