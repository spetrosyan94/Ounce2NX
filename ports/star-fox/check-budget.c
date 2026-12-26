#include <assert.h>
#include "sf_budget.h"
int main(void) {
 const uint64_t m=1ull<<20;
 assert(!sf_cinema_budget(111*m,0,0));
 assert(sf_cinema_budget(112*m,0,0));
 assert(sf_cinema_budget(114*m,16*m,16*m));
 assert(!sf_cinema_budget(111*m,16*m,16*m));
 assert(!sf_cinema_budget(95*m,0,999*m));
 assert(!sf_cinema_budget(101*m,0,10*m));
 assert(!sf_cinema_budget(0,1,16*m));
 for(unsigned mem=0;mem<256;mem++)for(unsigned fg=0;fg<=64;fg++){
  assert(sf_cinema_budget(3285*m,(3285-mem)*m,fg*m)==(mem+(fg<16?fg:16)>=112));
 }
}
