#include "kraftwerk/Target/AArch64/MachineState.h"

using namespace mlir;

namespace kraftwerk::a64 {

SmallVector<Value> MachineState::flatten() const {
  SmallVector<Value> out;
  out.append(x.begin(), x.end());
  out.append(flags.begin(), flags.end());
  out.append(v.begin(), v.end());
  out.push_back(tpidr);
  out.push_back(mem);
  return out;
}

MachineState MachineState::fromRange(ValueRange values) {
  assert(values.size() == kNumStateValues && "bad state arity");
  MachineState s;
  unsigned i = 0;
  for (auto &v : s.x)
    v = values[i++];
  for (auto &v : s.flags)
    v = values[i++];
  for (auto &v : s.v)
    v = values[i++];
  s.tpidr = values[i++];
  s.mem = values[i];
  return s;
}

} // namespace kraftwerk::a64
