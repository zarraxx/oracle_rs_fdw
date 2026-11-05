/* Host-build compatibility for the bundled PG 18 Linux headers.
 * Modern glibc declares the former xlocale interfaces in locale.h.
 * This include directory is used only by dev/build-oci.sh.
 */
#ifndef ORACLE_RS_FDW_HOST_XLOCALE_H
#define ORACLE_RS_FDW_HOST_XLOCALE_H
#include <locale.h>
#endif
