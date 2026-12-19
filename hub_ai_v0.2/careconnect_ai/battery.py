"""Battery state of charge and days-left for patient buttons.

Li-ion open-circuit voltage -> state of charge (SoC) via the cell's curve, then a 2-state Kalman
filter per button: x = [SoC (%), drain rate (% per day)].

The curve is flat between ~3.7 and 3.9 V, so the same voltage noise is worth far more SoC there.
The measurement noise R is therefore scaled by the local slope dSoC/dV: the filter trusts readings
near full/empty more than readings in the flat middle, which is the honest thing to do.

Readings above CHARGE_MV mean USB power (the ADC sees the charger, not the cell): they are not used
as SoC and they reset the filter when the button goes back to battery.
"""
from dataclasses import dataclass, field
import math

# Voltage at rest (mV) -> SoC (%). 503450 1000 mAh LiPo, light load (board awake, OLED on).
OCV = [(3300, 0.0), (3500, 3.0), (3600, 5.0), (3700, 15.0), (3750, 25.0), (3800, 40.0),
       (3850, 55.0), (3900, 65.0), (4000, 80.0), (4100, 90.0), (4200, 100.0)]
CHARGE_MV = 4250        # above this: on USB / charger, not a battery reading
NO_CELL_MV = 2800       # below this no cell is running the board: no battery, or the switch is off
                        # and the board runs on USB (the ADC floats; 1.3-2.8 V on board 1003, 19 Dec)
NO_BATT_SPREAD_MV = 250  # readings jumping this much within an hour: battery not connected
SIGMA_MV = 15.0         # ADC + load noise per reading (calibrate with run C)
EMPTY_SOC = 5.0         # "days left" counts down to this SoC


def soc_from_mv(mv: float) -> float:
    if mv <= OCV[0][0]:
        return 0.0
    if mv >= OCV[-1][0]:
        return 100.0
    for (v0, s0), (v1, s1) in zip(OCV, OCV[1:]):
        if v0 <= mv <= v1:
            return s0 + (s1 - s0) * (mv - v0) / (v1 - v0)
    return 0.0


def slope_soc_per_mv(mv: float) -> float:
    mv = min(max(mv, OCV[0][0] + 1), OCV[-1][0] - 1)
    for (v0, s0), (v1, s1) in zip(OCV, OCV[1:]):
        if v0 <= mv <= v1:
            return (s1 - s0) / (v1 - v0)
    return 0.1


@dataclass
class BatteryFilter:
    soc: float = float('nan')
    rate: float = -1.0          # %/day; prior: about 1 %/day (2-4 months on 1000 mAh)
    P: list = field(default_factory=lambda: [[400.0, 0.0], [0.0, 4.0]])
    t_last: float = float('nan')   # seconds (unix)
    state: str = 'unknown'         # unknown | battery | external_power | no_battery | no_cell
    n: int = 0
    recent: list = field(default_factory=list)   # (t, mv) of the last hour, for the no-battery check
    q_soc: float = 0.02            # process noise, SoC (%^2 per day)
    q_rate: float = 0.05           # process noise, rate ((%/day)^2 per day)

    def update(self, t: float, mv: float, used_pct: float = 0.0):
        """Add one reading at time t (s). used_pct: SoC used since the last reading according to the
        firmware's energy counters (fuel gauge), if the button reports them; 0 otherwise."""
        self.recent = [(tt, v) for (tt, v) in self.recent if t - tt < 3600] + [(t, mv)]
        vs = [v for _, v in self.recent]
        if len(vs) >= 3 and max(vs) - min(vs) > NO_BATT_SPREAD_MV and max(vs) > CHARGE_MV:
            self.state = 'no_battery'
            self.soc = float('nan')
            return
        if mv < NO_CELL_MV:
            # A Li-ion cell below 2.8 V cannot run the board, so the board is on USB without a cell
            self.state = 'no_cell'
            self.soc = float('nan')
            self.t_last = t
            return
        if mv > CHARGE_MV:
            self.state = 'external_power'
            self.soc = float('nan')        # restart once it is back on battery
            self.t_last = t
            return
        z = soc_from_mv(mv)
        R = (slope_soc_per_mv(mv) * SIGMA_MV) ** 2 + 0.25
        if self.state != 'battery' or math.isnan(self.soc):
            self.soc, self.t_last, self.n = z, t, 1
            self.P = [[R, 0.0], [0.0, 4.0]]
            self.rate = -1.0
            self.state = 'battery'
            return
        dt = max((t - self.t_last) / 86400.0, 1e-6)
        # predict
        s_pred = self.soc + self.rate * dt - used_pct
        r_pred = self.rate
        P = self.P
        p00 = P[0][0] + dt * (P[1][0] + P[0][1]) + dt * dt * P[1][1] + self.q_soc * dt
        p01 = P[0][1] + dt * P[1][1]
        p10 = P[1][0] + dt * P[1][1]
        p11 = P[1][1] + self.q_rate * dt
        # update with z
        S = p00 + R
        k0, k1 = p00 / S, p10 / S
        y = z - s_pred
        self.soc = s_pred + k0 * y
        self.rate = min(r_pred + k1 * y, 2.0)   # a battery does not gain charge on its own
        self.P = [[(1 - k0) * p00, (1 - k0) * p01], [p10 - k1 * p00, p11 - k1 * p01]]
        self.t_last, self.n = t, self.n + 1

    def days_left(self):
        """(estimate, low, high) days until EMPTY_SOC, or None while the trend is unknown."""
        if self.state != 'battery' or math.isnan(self.soc):
            return None
        if self.soc <= EMPTY_SOC:
            return (0.0, 0.0, 0.0)
        sd = math.sqrt(max(self.P[1][1], 1e-9))
        r, rhi, rlo = -self.rate, -self.rate + 1.64 * sd, -self.rate - 1.64 * sd   # drain > 0
        if r <= 0.02:
            return None
        rem = self.soc - EMPTY_SOC
        est = rem / r
        low = rem / rhi
        high = rem / rlo if rlo > 0.02 else float('inf')
        return (est, low, high)

    def summary(self):
        d = self.days_left()
        return {'state': self.state, 'soc': None if math.isnan(self.soc) else round(self.soc, 1),
                'drain_pct_per_day': round(-self.rate, 2), 'readings': self.n,
                'days_left': None if d is None else round(d[0], 1),
                'days_left_low': None if d is None else round(d[1], 1),
                'days_left_high': None if d is None or d[2] == float('inf') else (None if d is None else round(d[2], 1))}
