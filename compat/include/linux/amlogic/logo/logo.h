/* 7.2: platform_bus_type e const; o extern do logo.h do 3.10 conflita */
#define platform_bus_type vw_logo_platform_bus_type
#include_next <linux/amlogic/logo/logo.h>
#undef platform_bus_type
