#include <cassert>
#include <cstdio>

#include "../firmware/newhorizons_os/WifiRoamPolicy.h"

using nhos::WifiRoamPolicy;

// Seconds until the next scan at a steady RSSI (-1: none within `limit`).
static int nextScan(WifiRoamPolicy& p, int rssi, uint32_t& t, int limit) {
  for (int s = 1; s <= limit; ++s) {
    t += 1000;
    if (p.shouldScan(rssi, t)) {
      return s;
    }
  }
  return -1;
}

int main() {
  uint32_t t = 0xFFFFF000u;  // across the millis() wrap
  WifiRoamPolicy p;
  assert(p.takeSample(t) && !p.takeSample(t + 999) && p.takeSample(t + 1000));
  assert(nextScan(p, -60, t, 600) == -1);  // a good link is left alone
  assert(nextScan(p, 0, t, 60) == -1);     // unknown is not weak

  WifiRoamPolicy w;
  assert(nextScan(w, -88, t, 60) == 9);
  assert(w.shouldMove(-45) && w.shouldMove(-80));
  assert(!w.shouldMove(-82) && !w.shouldMove(0));  // not enough better / none found
  assert(nextScan(w, -88, t, 700) == 60);          // then less and less often
  assert(nextScan(w, -88, t, 700) == 120);
  assert(nextScan(w, -88, t, 700) == 240);
  assert(nextScan(w, -88, t, 700) == 480);
  assert(nextScan(w, -88, t, 700) == 600);
  assert(nextScan(w, -88, t, 700) == 600);

  WifiRoamPolicy m;  // moved to one that is weak as well: the wait stays
  assert(nextScan(m, -88, t, 60) == 9);
  m.linkChanged();
  assert(nextScan(m, -78, t, 700) == 60);
  m.linkChanged();
  assert(nextScan(m, -50, t, 60) == -1);  // a good one: the next spell starts fresh
  const int again = nextScan(m, -90, t, 60);
  assert(again > 0 && again < 20);

  WifiRoamPolicy d;  // one short dip (a hand over the antenna)
  assert(nextScan(d, -60, t, 10) == -1);
  assert(nextScan(d, -90, t, 5) == -1);
  assert(nextScan(d, -60, t, 60) == -1);
  std::puts("wifi roam policy tests passed");
}
