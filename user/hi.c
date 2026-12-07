// hi — minimal program used as the exec target of lab5 zerocopy
// (and as a named workload for lab4 observation).
#include "kernel/types.h"
#include "user/user.h"

int
main(int argc, char *argv[])
{
  printf("hi\n");
  exit(0);
}
