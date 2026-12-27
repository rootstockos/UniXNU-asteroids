// The battery values ../ShengBattmgr.c makes of the firmware's answers, above all the sign of the current.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../ShengBattmgr.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "battmgr_host.c:%d: %s\n", __LINE__, #x); exit(1); } } while (0)
static uint32_t get(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void put(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> 8 * i); }
// One whole refresh against a pretended firmware with this current (uA), voltage (uV) and charger state.
static ShengBatterySnapshot refresh(int32_t current, int32_t voltage, int online, int status) {
    ShengBattmgr b; ShengBatterySnapshot s; uint8_t q[SHENG_BATTMGR_REQUEST_BYTES], a[24];
    sheng_battmgr_init(&b); b.sdp_limit_ua = 0; sheng_battmgr_refresh(&b, 1);
    int result = 0, asked = 0;
    while (sheng_battmgr_next(&b, q)) {
        const uint32_t op = get(q + 8), property = get(q + 16);
        int32_t v = 0;
        CHECK(op == SHENG_BATTMGR_OP_BATTERY_GET || op == SHENG_BATTMGR_OP_USB_GET);      // it only asks, it sets nothing
        if (op == SHENG_BATTMGR_OP_BATTERY_GET) v = property == 0 ? status : property == 2 ? 1 : property == 4 ? 9975 : property == 7 ? voltage : property == 9 ? current :
                                                    property == 12 ? 3800 : property == 14 ? 5100000 : property == 17 ? 5253000 : 0;
        else v = property == 0 ? online : property == 1 ? 4935000 : property == 3 ? 837000 : 0;
        memcpy(a, q, 12); put(a + 12, property); put(a + 16, (uint32_t)v); put(a + 20, 0);
        result = sheng_battmgr_receive(&b, a, sizeof a); CHECK(++asked < 64);
    }
    CHECK(result == BmCycleDone);
    sheng_battmgr_snapshot(&b, &s);
    return s;
}
int main(void) {
    const int sign = SHENG_BATTMGR_DISCHARGE_POSITIVE ? -1 : 1;
    ShengBatterySnapshot s = refresh(373000, 4465000, 1, 1);        // the 3a on 2026-12-23: charging, the voltage above the one at rest
    CHECK(s.current_ma == sign * 373 && s.voltage_mv == 4465 && s.charging && s.external && s.percent == 100);
    s = refresh(-671000, 4420000, 1, 1);                            // more needed than the charger gives
    CHECK(s.current_ma == sign * -671);
    s = refresh(-250000, 4100000, 0, 2);                            // without a cable
    CHECK(s.current_ma == sign * -250 && !s.charging && !s.external);
    CHECK(refresh(0, 4100000, 0, 2).current_ma == 0);
    printf("battery values: ok (%s counts as positive)\n", sign < 0 ? "discharging" : "charging");
    return 0;
}
