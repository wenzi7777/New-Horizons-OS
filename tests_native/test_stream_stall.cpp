#include <cassert>
#include <cstdio>

#include "../firmware/newhorizons_os/StreamStall.h"

using namespace nhos;

int main() {
  SendStall s;
  assert(s.mayTry(100));
  s.refused(1000, 12);
  assert(!s.mayTry(2000) && s.mayTry(3000));  // 2 ms between tries
  s.refused(3000, 12);
  s.sent(51000);
  assert(s.stalls() == 1 && s.refusals() == 2 && s.longestUs() == 50000 && s.lastErrno() == 12);
  assert(s.mayTry(51001));
  SendStall w;  // across the micros() wrap
  w.refused(0xFFFFFF00u, 12);
  assert(!w.mayTry(0x10u) && w.mayTry(0x1000u));

  StreamWarning l;
  assert(!l.update(42, 0, false, false, 0));    // lost while searching: history
  assert(!l.update(42, 0, true, true, 100));
  assert(!l.update(43, 0, true, true, 200));    // the first frames to a new host
  assert(!l.update(43, 0, true, false, 2300));  // ... are not reported later either
  assert(l.update(44, 0, true, false, 2400));   // a lost frame
  assert(!l.update(44, 1, true, false, 2500));  // one or two long scans stay quiet
  assert(!l.update(44, 2, true, false, 2600));
  assert(l.update(44, 3, true, false, 2700));   // three within 5 s do not
  assert(!l.update(44, 5, true, false, 7600));
  assert(!l.update(44, 6, true, false, 7800));  // spread over windows
  assert(l.count() == 2);
  std::puts("stream stall tests passed");
}
