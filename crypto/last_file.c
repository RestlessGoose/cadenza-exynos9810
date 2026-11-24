#include <crypto/fips_marker.h>

__attribute__ ((section(".rodata"), unused))
const unsigned char last_crypto_rodata = 0x20;

__attribute__ ((section(".text"), unused))
void last_crypto_text(void){}

FIPS_INIT_MARKER
static void last_crypto_init(void){};
