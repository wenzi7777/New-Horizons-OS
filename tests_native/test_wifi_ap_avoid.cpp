#include <cassert>
#include <cstdio>

#include "../firmware/newhorizons_os/WifiApAvoid.h"
#include "../firmware/newhorizons_os/WifiRoamPolicy.h"

using nhos::WifiApAvoid;
using nhos::WifiRoamPolicy;

int main() {
  const uint8_t a[6] = {1, 2, 3, 4, 0x68, 0xF8};
  const uint8_t b[6] = {1, 2, 3, 4, 0xB0, 0xA0};
  uint32_t t = 0xFFFFF000u;  // across the millis() wrap

  WifiApAvoid v;
  assert(v.rank(a, -57, t) > v.rank(b, -73, t));  // the strongest at first
  v.failed(a, t);
  assert(v.avoided(a, t + 1) && !v.avoided(b, t + 1));
  assert(v.rank(b, -84, t + 1) > v.rank(a, -30, t + 1));
  v.failed(a, t + 5000);  // the same episode, noticed again
  assert(v.avoided(a, t + WifiApAvoid::kFirstMs - 1));
  t += WifiApAvoid::kFirstMs;
  assert(!v.avoided(a, t));
  assert(!v.avoided(a, t + 0x90000000u));  // still over much later
  v.failed(a, t);  // failed again: twice as long
  assert(v.avoided(a, t + 2 * WifiApAvoid::kFirstMs - 1));
  t += 2 * WifiApAvoid::kFirstMs;
  assert(!v.avoided(a, t));
  for (int i = 0; i < 12; ++i) {  // never past the limit
    v.failed(a, t);
    assert(v.avoided(a, t + 1));
    t += WifiApAvoid::kMaxMs;
    assert(!v.avoided(a, t));
  }
  v.worked(a);  // a good spell starts it afresh
  v.failed(a, t);
  assert(!v.avoided(a, t + WifiApAvoid::kFirstMs));

  v.clear();
  uint8_t many[6] = {9, 9, 9, 9, 9, 0};
  for (int i = 0; i < 9; ++i) {  // the oldest makes room
    many[5] = static_cast<uint8_t>(i);
    v.failed(many, t);
    assert(v.avoided(many, t));
  }
  many[5] = 0;
  assert(!v.avoided(many, t));

  // Leaving an AP on which the relay went silent.
  WifiRoamPolicy p;
  uint32_t n = 0xFFFFE000u;
  auto next = [&](bool lost, int limit) {
    for (int s = 1; s <= limit; ++s) {
      n += 1000;
      if (p.shouldLeave(lost, n)) {
        return s;
      }
    }
    return -1;
  };
  assert(next(false, 300) == -1);
  assert(next(true, 60) == 11);
  assert(next(true, 700) == 60);  // the relay is just closed: less and less often
  assert(next(true, 700) == 120);
  assert(next(false, 5) == -1);
  assert(next(true, 700) > 60);  // back for a moment does not reset it
  assert(next(false, 61) == -1);
  assert(next(true, 60) == 11);  // back for a minute does
  std::puts("wifi ap avoid tests passed");
}
