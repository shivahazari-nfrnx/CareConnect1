"""CC-RL-01 floor relay / hub radio: schematic (netlist) and placement.

Power: USB-C 5 V -> 1.1 A PTC -> TP4056 charger (600 mA, NTC window) for one Li-ion cell; load sharing
(B5819W from USB, AO3401A from the cell, gate = VBUS) -> VSYS -> AP2112K-3.3 -> 3V3.
USB-UART: CH340C powered from its own AP2112K on VBUS (never back-powers the system), 470R in RX/TX,
classic two-transistor auto-program circuit on EN/IO0.
Radio: Seeed Wio-SX1262 (IPEX) -> IPEX-to-SMA bulkhead pigtail on the enclosure.
Pin map = Heltec WiFi LoRa 32 V3 (same firmware), plus VBUS sense GPIO15, charge status GPIO16, buzzer GPIO47.
"""
from board import Board

R0603 = "Resistor_SMD:R_0603_1608Metric"
R0402 = "Resistor_SMD:R_0402_1005Metric"
C0603 = "Capacitor_SMD:C_0603_1608Metric"
C0805 = "Capacitor_SMD:C_0805_2012Metric"
C1206 = "Capacitor_SMD:C_1206_3216Metric"
SOT23 = "Package_TO_SOT_SMD:SOT-23"
SOT235 = "Package_TO_SOT_SMD:SOT-23-5"
LED = "LED_SMD:LED_0603_1608Metric"


def build():
    b = Board("CC-RL-01", 80.0, 55.0, "CareConnect floor relay / hub radio")
    b.planes = {"In1.Cu": "GND", "In2.Cu": "3V3"}
    b.netclass = {n: 0.4 for n in ("VBUS_C", "VBUS", "VSYS", "VBAT", "3V3", "GND")}
    ux, uy = 64.25, 22.0          # ESP32 module centre; antenna to the right edge

    b.add("U1", "Espressif:ESP32-S3-WROOM-1", "ESP32-S3-WROOM-1-N8", "ESP32-S3-WROOM-1-N8", (ux, uy), 270, {
        "1": "GND", "2": "3V3", "3": "EN", "8": "VBUS_S", "9": "CHRG_S", "10": "I2C_SDA", "11": "I2C_SCL",
        "12": "LORA_NSS", "13": "USB_DN_ESP", "14": "USB_DP_ESP",
        "17": "LORA_SCK", "18": "LORA_MOSI", "19": "LORA_MISO", "20": "LORA_RST", "21": "LORA_BUSY", "22": "LORA_DIO1",
        "24": "BUZ", "25": "LED_R", "27": "IO0", "28": "LED_G", "30": "DIV_EN", "31": "LORA_RXEN",
        "36": "RXD0", "37": "TXD0", "39": "ADC_BAT", "40": "GND", "41": "GND"})
    b.add("R33", R0603, "100k", "RC0603FR-07100KL", (57.0, 9.0), 0, {"1": "VBUS", "2": "VBUS_S"})
    b.add("R34", R0603, "100k", "RC0603FR-07100KL", (60.5, 9.0), 0, {"1": "VBUS_S", "2": "GND"})
    b.add("R10", R0603, "10k", "RC0603FR-0710KL", (66.0, 9.0), 0, {"1": "3V3", "2": "EN"})
    b.add("C9", C0603, "1uF", "CL10A105KB8NNNC", (69.4, 9.0), 0, {"1": "EN", "2": "GND"})
    b.add("C6", C0603, "100nF", "CL10B104KB8NNNC", (72.8, 9.0), 0, {"1": "3V3", "2": "GND"})
    b.add("C10", C0805, "10uF", "CL21A106KAYNNNE", (76.6, 9.0), 0, {"1": "3V3", "2": "GND"})
    b.add("R11", R0603, "10k", "RC0603FR-0710KL", (57.5, 39.5), 0, {"1": "3V3", "2": "IO0"})

    # --- LoRa radio
    b.add("U2", "Seeed:MODULE12P", "Wio-SX1262", "Seeed 114993390 Wio-SX1262 (IPEX)", (26.0, 25.0), 0, {
        "1": "LORA_RXEN", "2": "MISO_M", "3": "MOSI_M", "4": "SCK_M", "5": "LORA_RST", "6": "NSS_M",
        "7": "GND", "8": "3V3", "10": "GND", "11": "LORA_BUSY", "12": "LORA_DIO1"},
        note="IPEX to SMA bulkhead pigtail, 868 MHz 2 dBi antenna on the enclosure")
    for i, (m, s) in enumerate((("SCK_M", "LORA_SCK"), ("MOSI_M", "LORA_MOSI"), ("MISO_M", "LORA_MISO"), ("NSS_M", "LORA_NSS"))):
        b.add(f"R{i + 1}", R0402, "47R", "RC0402FR-0747RL", (51.0, 17.6 + 1.25 * i), 0, {"1": m, "2": s})
    b.add("C7", C0603, "100nF", "CL10B104KB8NNNC", (36.2, 27.4), 0, {"1": "3V3", "2": "GND"})
    b.add("C8", C0805, "10uF", "CL21A106KAYNNNE", (32.6, 27.6), 0, {"1": "3V3", "2": "GND"})

    # --- battery and charger
    b.add("J2", "Connector_JST:JST_PH_B3B-PH-K_1x03_P2.00mm_Vertical", "BATT 1S Li-ion + NTC", "JST B3B-PH-K-S",
          (3.0, 30.0), 90, {"1": "VBAT", "2": "NTC_T", "3": "GND"}, note="Pin 2 = 10k NTC in the battery pack")
    b.add("U3", "Package_SO:SOIC-8-1EP_3.9x4.9mm_P1.27mm_EP2.29x3mm", "TP4056", "TP4056 (ESOP-8)", (12.5, 30.0), 0, {
        "1": "NTC_T", "2": "PROG", "3": "GND", "4": "VBUS", "5": "VBAT", "6": "STDBY", "7": "CHRG", "8": "VBUS", "9": "GND"},
        note="Charge current = 1200 / R_PROG = 600 mA with 2.0 k")
    b.add("R23", R0603, "5.6k", "RC0603FR-075K6L", (10.0, 25.5), 0, {"1": "VBUS", "2": "NTC_T"},
          note="With 10k NTC: charge only between about 0 and 45 C")
    b.add("R24", R0603, "10k", "RC0603FR-0710KL", (13.5, 25.5), 0, {"1": "NTC_T", "2": "GND"}, dnp=True,
          note="Fit only for a pack without NTC (disables temperature protection)")
    b.add("R22", R0603, "2.0k", "RC0603FR-072KL", (10.0, 34.5), 0, {"1": "PROG", "2": "GND"})
    b.add("C11", C0805, "10uF", "CL21A106KAYNNNE", (14.0, 34.6), 0, {"1": "VBUS", "2": "GND"})
    b.add("C12", C0805, "10uF", "CL21A106KAYNNNE", (19.0, 32.0), 90, {"1": "VBAT", "2": "GND"})
    b.add("D10", LED, "GREEN", "LTST-C191KGKT", (19.0, 27.0), 0, {"1": "STDBY", "2": "LED10_A"})
    b.add("R25", R0603, "1k", "RC0603FR-071KL", (22.5, 27.0), 0, {"1": "LED10_A", "2": "VBUS"})
    b.add("D11", LED, "RED", "LTST-C191KRKT", (19.0, 29.0), 0, {"1": "CHRG", "2": "LED11_A"})
    b.add("R26", R0603, "1k", "RC0603FR-071KL", (22.5, 29.0), 0, {"1": "LED11_A", "2": "VBUS"})
    b.add("R27", R0603, "10k", "RC0603FR-0710KL", (22.5, 31.0), 0, {"1": "CHRG", "2": "CHRG_S"},
          note="Charge status to GPIO16 (enable internal pull-up)")

    # --- load sharing and system regulator
    b.add("D8", "Diode_SMD:D_SOD-123", "B5819W", "B5819W", (12.0, 38.5), 0, {"1": "VSYS", "2": "VBUS"})
    b.add("Q1", SOT23, "AO3401A", "AO3401A", (18.5, 38.5), 0, {"1": "VBUS", "2": "VSYS", "3": "VBAT"},
          note="Cell to VSYS when USB is absent")
    b.add("R28", R0603, "100k", "RC0603FR-07100KL", (22.3, 37.0), 0, {"1": "VBUS", "2": "GND"})
    b.add("U4", SOT235, "AP2112K-3.3", "AP2112K-3.3TRG1", (26.0, 36.0), 0, {"1": "VSYS", "2": "GND", "3": "VSYS", "5": "3V3"})
    b.add("C13", C0805, "10uF", "CL21A106KAYNNNE", (26.0, 32.0), 0, {"1": "VSYS", "2": "GND"})
    b.add("C14", C1206, "47uF", "CL31A476MQHNNNE", (31.5, 36.0), 90, {"1": "3V3", "2": "GND"})
    b.add("C15", C0805, "10uF", "CL21A106KAYNNNE", (31.5, 31.5), 90, {"1": "3V3", "2": "GND"})

    # --- USB-C, protection, USB-UART
    usb = {"A4": "VBUS_C", "A9": "VBUS_C", "B4": "VBUS_C", "B9": "VBUS_C",
           "A1": "GND", "A12": "GND", "B1": "GND", "B12": "GND", "S1": "GND",
           "A5": "CC1", "B5": "CC2", "A6": "USB_DP", "B6": "USB_DP", "A7": "USB_DN", "B7": "USB_DN"}
    b.add("J1", "Connector_USB:USB_C_Receptacle_HRO_TYPE-C-31-M-12", "USB-C", "HRO TYPE-C-31-M-12", (16.0, 51.35), 0, usb)
    b.add("F1", "Fuse:Fuse_1206_3216Metric", "1.1A PTC", "Bourns MF-NSMF110-2", (9.0, 44.0), 0, {"1": "VBUS_C", "2": "VBUS"})
    b.add("R20", R0603, "5.1k", "RC0603FR-075K1L", (13.0, 44.0), 0, {"1": "CC1", "2": "GND"})
    b.add("R21", R0603, "5.1k", "RC0603FR-075K1L", (16.5, 44.0), 0, {"1": "CC2", "2": "GND"})
    b.add("U5", "Package_TO_SOT_SMD:SOT-23-6", "USBLC6-2SC6", "USBLC6-2SC6", (21.5, 43.6), 0,
          {"1": "USB_DP", "2": "GND", "3": "USB_DN", "4": "USB_DN", "5": "VBUS_C", "6": "USB_DP"})
    b.add("U6", "Package_SO:SOIC-16_3.9x9.9mm_P1.27mm", "CH340C", "CH340C", (29.0, 46.0), 0, {
        "1": "GND", "2": "CH_TXD", "3": "CH_RXD", "4": "CH_3V3", "5": "USB_DP", "6": "USB_DN",
        "13": "DTR", "14": "RTS", "16": "CH_3V3"}, note="V3 tied to VCC for 3.3 V operation")
    b.add("C18", C0603, "100nF", "CL10B104KB8NNNC", (28.8, 39.2), 0, {"1": "CH_3V3", "2": "GND"})
    b.add("C17", C0603, "100nF", "CL10B104KB8NNNC", (34.5, 41.0), 0, {"1": "CH_3V3", "2": "GND"})
    b.add("R29", R0603, "470R", "RC0603FR-07470RL", (23.0, 39.2), 0, {"1": "CH_TXD", "2": "RXD0"})
    b.add("R30", R0603, "470R", "RC0603FR-07470RL", (23.0, 41.0), 0, {"1": "TXD0", "2": "CH_RXD"})
    b.add("U7", SOT235, "AP2112K-3.3", "AP2112K-3.3TRG1", (36.0, 50.0), 0, {"1": "VBUS", "2": "GND", "3": "VBUS", "5": "CH_3V3"},
          note="Powers CH340C from USB only")
    b.add("C16", C0603, "1uF", "CL10A105KB8NNNC", (36.0, 53.3), 0, {"1": "VBUS", "2": "GND"})
    b.add("C19", C0603, "1uF", "CL10A105KB8NNNC", (39.5, 50.0), 90, {"1": "CH_3V3", "2": "GND"})
    b.add("Q5", SOT23, "MMBT3904", "MMBT3904LT1G", (38.5, 42.5), 0, {"1": "Q5_B", "2": "RTS", "3": "EN"})
    b.add("R31", R0603, "10k", "RC0603FR-0710KL", (42.0, 42.5), 0, {"1": "DTR", "2": "Q5_B"})
    b.add("Q6", SOT23, "MMBT3904", "MMBT3904LT1G", (38.5, 46.0), 0, {"1": "Q6_B", "2": "DTR", "3": "IO0"})
    b.add("R32", R0603, "10k", "RC0603FR-0710KL", (42.0, 46.0), 0, {"1": "RTS", "2": "Q6_B"})

    # --- buzzer (fitted on relays)
    b.add("LS1", "Buzzer_Beeper:Buzzer_12x9.5RM7.6", "BUZZER", "Magnetic 3V 12mm (e.g. MLT-8530 class)", (42.0, 34.0), 0,
          {"1": "3V3", "2": "BUZ_D"})
    b.add("Q4", SOT23, "2N7002", "2N7002-7-F", (65.0, 35.0), 0, {"1": "BUZ_G", "2": "GND", "3": "BUZ_D"})
    b.add("R18", R0402, "100R", "RC0402FR-07100RL", (68.5, 34.2), 0, {"1": "BUZ", "2": "BUZ_G"})
    b.add("R19", R0402, "100k", "RC0402FR-07100KL", (68.5, 35.8), 0, {"1": "BUZ_G", "2": "GND"})
    b.add("D7", "Diode_SMD:D_SOD-323", "BAT54WS", "BAT54WS-7-F", (72.3, 35.0), 0, {"1": "3V3", "2": "BUZ_D"})

    # --- status LEDs
    b.add("D5", LED, "GREEN", "LTST-C191KGKT", (57.5, 34.5), 0, {"1": "GND", "2": "LEDG_A"})
    b.add("R16", R0603, "1k", "RC0603FR-071KL", (61.0, 34.5), 0, {"1": "LEDG_A", "2": "LED_G"})
    b.add("D6", LED, "RED", "LTST-C191KRKT", (57.5, 36.8), 0, {"1": "GND", "2": "LEDR_A"})
    b.add("R17", R0603, "1k", "RC0603FR-071KL", (61.0, 36.8), 0, {"1": "LEDR_A", "2": "LED_R"})

    # --- battery measurement (same as patient button: GPIO37 enables, ADC GPIO1, x4.9)
    b.add("Q2", SOT23, "DMG2305UX", "DMG2305UX-7", (70.0, 40.0), 0, {"1": "Q2_G", "2": "VBAT", "3": "VDIV"})
    b.add("Q3", SOT23, "2N7002", "2N7002-7-F", (70.0, 44.0), 0, {"1": "DIV_EN", "2": "GND", "3": "Q2_G"})
    b.add("R6", R0603, "100k", "RC0603FR-07100KL", (66.0, 39.8), 0, {"1": "VBAT", "2": "Q2_G"})
    b.add("R7", R0603, "100k", "RC0603FR-07100KL", (66.0, 42.0), 0, {"1": "DIV_EN", "2": "GND"})
    b.add("R8", R0603, "390k", "RC0603FR-07390KL", (66.0, 44.2), 0, {"1": "VDIV", "2": "ADC_BAT"})
    b.add("R9", R0603, "100k", "RC0603FR-07100KL", (62.0, 44.2), 0, {"1": "ADC_BAT", "2": "GND"})

    # --- buttons, optional display header, test points, holes
    b.add("SW1", "Button_Switch_SMD:SW_SPST_B3U-1000P", "BOOT", "Omron B3U-1000P", (48.0, 51.6), 0, {"1": "IO0", "2": "GND"})
    b.add("SW2", "Button_Switch_SMD:SW_SPST_B3U-1000P", "RESET", "Omron B3U-1000P", (54.0, 51.6), 0, {"1": "EN", "2": "GND"})
    b.add("J3", "Connector_PinHeader_2.54mm:PinHeader_1x04_P2.54mm_Vertical", "OLED I2C", "2.54 mm header", (30.0, 3.2), 90,
          {"1": "GND", "2": "3V3", "3": "I2C_SCL", "4": "I2C_SDA"}, dnp=True, note="Optional SSD1306 display (module has pull-ups)")
    tp = "TestPoint:TestPoint_Pad_D1.0mm"
    for ref, net, at in (("TP1", "USB_DN_ESP", (44.0, 3.5)), ("TP2", "USB_DP_ESP", (46.5, 3.5)), ("TP3", "3V3", (49.0, 3.5)),
                         ("TP4", "GND", (51.5, 3.5)), ("TP5", "VBAT", (7.0, 21.0)), ("TP6", "VSYS", (16.0, 41.5)),
                         ("TP7", "VBUS", (4.0, 42.0))):
        b.add(ref, tp, net, "", at, 0, {"1": net})
    mh = "MountingHole:MountingHole_3.2mm_M3"
    for i, at in enumerate(((3.5, 3.5), (76.5, 3.5), (3.5, 51.5), (76.5, 51.5)), 1):
        b.add(f"H{i}", mh, "M3", "", at)

    f = ["F.Cu"]
    dx, dy = ux - 48.25, uy - 21.0
    for (x1, y1, x2, y2) in ((39.8, 13.3, 46.44, 28.7), (51.14, 13.3, 57.9, 28.7), (46.44, 13.3, 51.14, 17.15), (46.44, 21.85, 51.14, 28.7)):
        b.keepout_rects.append((x1 + dx, y1 + dy, x2 + dx, y2 + dy, f))
    b.keepout_rects.append((26.3, 15.4, 37.3, 23.6, f))
    b.texts += [(14.0, 9.0, "CareConnect CC-RL-01", 1.6, "B.SilkS"), (14.0, 12.0, "Floor relay / hub  Rev 0.1", 1.1, "B.SilkS"),
                (14.0, 14.5, "4L 1.6mm ENIG", 1.0, "B.SilkS"), (6.0, 33.8, "BATT", 0.9, "F.SilkS")]
    return b
