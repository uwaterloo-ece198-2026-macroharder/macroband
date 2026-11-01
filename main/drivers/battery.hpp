#pragma once

namespace band {

// Battery abstraction. Returns 0..100, or -1 when the state of charge is
// unknown (the power-bank prototype has no fuel gauge).
class Battery {
public:
    virtual ~Battery() = default;
    virtual int readPercent() = 0;
    virtual bool isLow() const { return false; }
};

class UnknownBattery final : public Battery {
public:
    int readPercent() override { return -1; }
};

}  // namespace band
