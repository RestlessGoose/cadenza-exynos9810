#include <crypto/fips_marker.h>

__attribute__ ((section(".rodata"), unused))
const unsigned char first_crypto_asm_rodata = 0x10;

__attribute__ ((section(".text"), unused))
void first_crypto_asm_text(void){}

FIPS_INIT_MARKER
static void first_crypto_asm_init(void){};
