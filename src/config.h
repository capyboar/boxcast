#ifndef BC_CONFIG_H
#define BC_CONFIG_H

#include "boxcast.h"

void bc_config_defaults(bc_config *cfg);
int bc_config_parse(bc_config *cfg, int argc, char **argv);
void bc_config_usage(const char *argv0);

#endif
