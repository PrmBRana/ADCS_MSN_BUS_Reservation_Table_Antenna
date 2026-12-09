/****************************************************************************
 * apps/examples/MSN_BUS/adcs_start_main.c
 *
 * NSH built-in `start` command: read and display 1 minute of ADCS data
 * via debug console only (no flash storage, no UART7 OBC transmission).
 ****************************************************************************/

#include <nuttx/config.h>
#include <stdio.h>

extern int msn_bus_adcs_debug_run(void);

int main(int argc, FAR char *argv[])
{
  (void)argc;
  (void)argv;
  return msn_bus_adcs_debug_run();
}
