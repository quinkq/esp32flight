/*
 * The weather station's calibration (calibration.h; "Settings" in
 * DISPLAY.md, in the planning notes).
 *
 *  - Offsets for the outdoor SHT40 and the indoor sensor; none for the
 *    BME280's humidity, which isn't shown (open decision #6).
 *  - Indoors, a temperature offset also moves the humidity: the sensor's
 *    air is warmed by the display, so its humidity is recalculated for the
 *    room's temperature at the same water content (2026-12-03).
 *  - Pressure at sea level with the usual barometric formula, from the
 *    station's altitude and the outdoor temperature:
 *    p0 = p * (1 - 0.0065 h / (T + 0.0065 h + 273.15)) ^ -5.257
 */
#include "calibration.h"

#include <math.h>
#include "altitude.h"
#include "ws_settings.h"

void calibration_get(calibration_t *c)
{
    ws_settings_t cfg;
    ws_settings_get(&cfg);
    *c = (calibration_t){
        .out_t = cfg.cal_out_t,
        .out_rh = cfg.cal_out_rh,
        .in_t = cfg.cal_in_t,
        .in_rh = cfg.cal_in_rh,
        .bat_trim_pm = cfg.bat_trim_pm,
    };
    c->have_alt = altitude_m(&cfg, &c->alt_m);
}

static uint16_t humidity(int32_t rh)
{
    return (uint16_t)(rh < 0 ? 0 : rh > 10000 ? 10000 : rh);
}

void calibration_apply(const calibration_t *c, readings_slot_t *s)
{
    if (s->flags & READINGS_SHT_OK) {
        s->sht_t = (int16_t)(s->sht_t + c->out_t);
        s->sht_rh = humidity((int32_t)s->sht_rh + c->out_rh);
    }
    if (s->flags & READINGS_INDOOR_OK) {
        calibration_indoor(c, &s->in_t, &s->in_rh);
    }
    if (s->bat_mv != WS_LINK_NO_U16) {
        const int32_t mv = ((int32_t)s->bat_mv * (1000 + c->bat_trim_pm) + 500) / 1000;
        s->bat_mv = (uint16_t)(mv < 0 ? 0 : mv >= WS_LINK_NO_U16 ? WS_LINK_NO_U16 - 1 : mv);
    }
    if ((s->flags & READINGS_BME_OK) && c->have_alt) {
        /* the outdoor temperature: the SHT40's (already corrected), else the BME280's */
        const double t = (s->flags & READINGS_SHT_OK) ? s->sht_t / 100.0 : s->bme_t / 100.0;
        const double h = c->alt_m;
        const double p0 = s->bme_p / 10.0 * pow(1.0 - 0.0065 * h / (t + 0.0065 * h + 273.15), -5.257);
        s->bme_p = (uint16_t)lround(p0 * 10.0);
    }
}

/* the saturation vapour pressure's temperature part (Magnus, the
 * coefficients in Sensirion's dew-point note; its 6.112 hPa cancels in the
 * ratio below) */
static double vapour(double t_c)
{
    return exp(17.62 * t_c / (243.12 + t_c));
}

void calibration_indoor(const calibration_t *c, int16_t *t, uint16_t *rh)
{
    const int16_t measured = *t;
    *t = (int16_t)(*t + c->in_t);
    int32_t h = *rh;
    if (c->in_t != 0) {
        /* The indoor sensor sits in air warmed by the display, so its
           temperature offset is mostly that warmth (2026-12-03: 1.6 °C in
           the housing). The air holds the same water at the room's
           temperature, where its relative humidity is higher by the
           ratio of saturation pressures. The humidity offset then only
           corrects the sensor itself. */
        h = (int32_t)lround(h * vapour(measured / 100.0) / vapour(*t / 100.0));
    }
    *rh = humidity(h + c->in_rh);
}
