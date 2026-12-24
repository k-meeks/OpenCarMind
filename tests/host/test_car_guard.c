/* The rules that end a connection to the car (main/car_guard.c) */
#include "car_guard.h"
#include <stdio.h>
#include <string.h>
static int fails, checks;
#define CHECK(x) do { checks++; if (!(x)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)

int main(void)
{
    /* good answers */
    CHECK(cg_judge("010C", "410C0000", false) == CG_OK);
    CHECK(cg_judge("010C", "41 0C 1A F8", false) == CG_OK);
    CHECK(cg_judge("010C1", "410C1AF8", false) == CG_OK);                       /* with a response count */
    CHECK(cg_judge("0100", "SEARCHING...\n4100BE3FA813", false) == CG_OK);
    CHECK(cg_judge("0100", "BUS INIT: OK\n4100BE3FA813", false) == CG_OK);
    CHECK(cg_judge("0100", "4100BE3FA813\n410080000001", false) == CG_OK);      /* two computers, older car */
    CHECK(cg_judge("03", "4300", false) == CG_OK);
    CHECK(cg_judge("03", "00A\n0:430401430196\n1:02340457000000", false) == CG_OK);
    CHECK(cg_judge("22F40C", "62F40C1AF8", false) == CG_OK);
    CHECK(cg_judge("0902", "014\n0:490201314433\n1:47503030523535\n2:42313233343536", false) == CG_OK);
    /* nothing to say */
    CHECK(cg_judge("0A", "NO DATA", false) == CG_NODATA);
    CHECK(cg_judge("0902", "7F0912", false) == CG_NODATA);
    /* wrong */
    CHECK(cg_judge("010C", "410D00", false) == CG_BAD);                         /* the answer to another request */
    CHECK(cg_judge("010C", "?", false) == CG_BAD);
    CHECK(cg_judge("010C", "", false) == CG_BAD);
    CHECK(cg_judge("010C", "410CZZ00", false) == CG_BAD);
    CHECK(cg_judge("010C", "410C", true) == CG_QUIET);
    /* the network, or the adapter's supply: also when no prompt followed */
    static const char *bus[] = {"CAN ERROR", "BUS ERROR", "FB ERROR", "410C0000\n<DATA ERROR", "<RX ERROR", "BUFFER FULL", "BUS BUSY",
                                "UNABLE TO CONNECT", "BUS INIT: ...ERROR", "ACT ALERT", "LV RESET", "LP ALERT", "ERR94", "STOPPED"};
    for (size_t i = 0; i < sizeof bus / sizeof *bus; i++) {
        CHECK(cg_judge("010C", bus[i], false) == CG_BUS);
        CHECK(cg_judge("010C", bus[i], true) == CG_BUS);
    }
    /* counting */
    cg_t g = {0};
    CHECK(cg_step(&g, CG_BUS) != NULL);                                         /* the first one ends it */
    memset(&g, 0, sizeof g);
    CHECK(!cg_step(&g, CG_BAD)); CHECK(!cg_step(&g, CG_OK)); CHECK(!cg_step(&g, CG_BAD)); CHECK(cg_step(&g, CG_BAD));
    memset(&g, 0, sizeof g);
    CHECK(!cg_step(&g, CG_QUIET)); CHECK(cg_step(&g, CG_QUIET));
    memset(&g, 0, sizeof g);
    for (int i = 0; i < 9; i++) CHECK(!cg_step(&g, CG_NODATA));
    CHECK(cg_step(&g, CG_NODATA));
    /* VIN (an invented one) */
    char v[18];
    CHECK(cg_vin("014\n0:490201314433\n1:47503030523535\n2:42313233343536", v) && !strcmp(v, "1D3GP00R55B123456"));
    CHECK(!cg_vin("014\n0:490201314433\n1:47503030523535\n2:423132333435", v));           /* cut short */
    CHECK(!cg_vin("014\n0:490201314433\n1:47503030523535\n2:42313233343500", v));         /* a byte lost */
    /* two computers' replies mixed: this gave a wrong 17-character VIN in the first car test */
    CHECK(!cg_vin("014\n014\n0:490201314433\n0:490201314433\n1:47503030523535\n1:47503030523535\n2:42313233343536\n2:42313233343536", v));
    CHECK(v[0] == 0);
    printf("car guard: %d checks, %d failures\n", checks, fails);
    return fails != 0;
}
