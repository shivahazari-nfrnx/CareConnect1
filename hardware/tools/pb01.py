"""CC-PB-01 patient call button: schematic (netlist) and placement.

Power: 3 x AA (lithium preferred) -> 0R measurement jumper -> P-MOSFET reverse protection -> TPS7A0233 LDO (25 nA Iq) -> 3V3.
Radio: Seeed Wio-SX1262 module (TCXO on DIO3, DIO2 drives TX switch, RF_SW high = receive), IPEX antenna.
Pin map follows the Heltec WiFi LoRa 32 V3 so the CareConnect firmware runs with minimal changes.
"""
from board import Board

R0603 = "Resistor_SMD:R_0603_1608Metric"
R0402 = "Resistor_SMD:R_0402_1005Metric"
C0603 = "Capacitor_SMD:C_0603_1608Metric"
C0805 = "Capacitor_SMD:C_0805_2012Metric"
C1206 = "Capacitor_SMD:C_1206_3216Metric"
SOT23 = "Package_TO_SOT_SMD:SOT-23"
SOT235 = "Package_TO_SOT_SMD:SOT-23-5"


def build():
    b = Board("CC-PB-01", 64.0, 42.0, "CareConnect patient call button")
    b.planes = {"In1.Cu": "GND", "In2.Cu": "3V3"}
    b.netclass = {"VBAT_IN": 0.4, "VBAT_J": 0.4, "VBATP": 0.4, "3V3": 0.4, "GND": 0.4}

    # --- processor
    b.add("U1", "Espressif:ESP32-S3-WROOM-1", "ESP32-S3-WROOM-1-N8", "ESP32-S3-WROOM-1-N8", (48.25, 21.0), 270, {
        "1": "GND", "2": "3V3", "3": "EN",
        "4": "KEY_EMERG", "5": "KEY_NURSE", "6": "KEY_FOOD", "7": "KEY_CLEAN",
        "12": "LORA_NSS", "13": "USB_DN", "14": "USB_DP",
        "17": "LORA_SCK", "18": "LORA_MOSI", "19": "LORA_MISO", "20": "LORA_RST", "21": "LORA_BUSY", "22": "LORA_DIO1",
        "24": "BUZ", "25": "LED_R", "27": "IO0", "28": "LED_G", "30": "DIV_EN", "31": "LORA_RXEN",
        "36": "RXD0", "37": "TXD0", "39": "ADC_BAT", "40": "GND", "41": "GND"})
    b.add("C6", C0603, "100nF", "CL10B104KB8NNNC", (56.8, 8.2), 0, {"1": "3V3", "2": "GND"})
    b.add("C10", C0805, "10uF", "CL21A106KAYNNNE", (60.6, 8.2), 0, {"1": "3V3", "2": "GND"})
    b.add("R10", R0603, "10k", "RC0603FR-0710KL", (50.0, 8.2), 0, {"1": "3V3", "2": "EN"})
    b.add("C9", C0603, "1uF", "CL10A105KB8NNNC", (53.4, 8.2), 0, {"1": "EN", "2": "GND"})
    b.add("R11", R0603, "10k", "RC0603FR-0710KL", (40.0, 32.3), 0, {"1": "3V3", "2": "IO0"})

    # --- LoRa radio
    b.add("U2", "Seeed:MODULE12P", "Wio-SX1262", "Seeed 114993390 Wio-SX1262 (IPEX)", (6.0, 25.0), 0, {
        "1": "LORA_RXEN", "2": "MISO_M", "3": "MOSI_M", "4": "SCK_M", "5": "LORA_RST", "6": "NSS_M",
        "7": "GND", "8": "3V3", "10": "GND", "11": "LORA_BUSY", "12": "LORA_DIO1"})
    b.add("R1", R0402, "47R", "RC0402FR-0747RL", (35.0, 16.6), 0, {"1": "SCK_M", "2": "LORA_SCK"})
    b.add("R2", R0402, "47R", "RC0402FR-0747RL", (35.0, 17.85), 0, {"1": "MOSI_M", "2": "LORA_MOSI"})
    b.add("R3", R0402, "47R", "RC0402FR-0747RL", (35.0, 19.1), 0, {"1": "MISO_M", "2": "LORA_MISO"})
    b.add("R4", R0402, "47R", "RC0402FR-0747RL", (35.0, 20.35), 0, {"1": "NSS_M", "2": "LORA_NSS"})
    b.add("C7", C0603, "100nF", "CL10B104KB8NNNC", (16.2, 27.4), 0, {"1": "3V3", "2": "GND"})
    b.add("C8", C0805, "10uF", "CL21A106KAYNNNE", (12.6, 27.6), 0, {"1": "3V3", "2": "GND"})

    # --- power: 3 x AA -> jumper -> reverse protection -> LDO
    b.add("J1", "Connector_JST:JST_PH_B2B-PH-K_1x02_P2.00mm_Vertical", "BATT 3xAA", "JST B2B-PH-K-S", (2.6, 36.0), 0,
          {"1": "VBAT_IN", "2": "GND"})
    b.add("JP1", "Resistor_SMD:R_0805_2012Metric", "0R (I-meas)", "RC0805JR-070RL", (10.5, 39.5), 0,
          {"1": "VBAT_IN", "2": "VBAT_J"}, note="Remove to measure sleep current")
    b.add("Q1", SOT23, "DMG2305UX", "DMG2305UX-7", (10.5, 35.5), 0, {"1": "Q1_G", "2": "VBATP", "3": "VBAT_J"},
          note="Reverse-battery protection, P-channel")
    b.add("R5", R0603, "10k", "RC0603FR-0710KL", (10.5, 32.3), 0, {"1": "Q1_G", "2": "GND"})
    b.add("C1", C0805, "10uF", "CL21A106KAYNNNE", (14.8, 39.5), 0, {"1": "VBATP", "2": "GND"})
    b.add("C2", C0603, "100nF", "CL10B104KB8NNNC", (14.8, 36.6), 0, {"1": "VBATP", "2": "GND"})
    b.add("U3", SOT235, "TPS7A0233", "TPS7A0233PDBVR", (19.0, 37.6), 0,
          {"1": "VBATP", "2": "GND", "3": "VBATP", "5": "3V3"}, note="25 nA Iq LDO, 200 mA")
    b.add("C3", C1206, "47uF", "CL31A476MQHNNNE", (24.5, 36.0), 0, {"1": "3V3", "2": "GND"})
    b.add("C4", C1206, "47uF", "CL31A476MQHNNNE", (24.5, 39.5), 0, {"1": "3V3", "2": "GND"})
    b.add("C5", C0805, "10uF", "CL21A106KAYNNNE", (28.8, 36.0), 0, {"1": "3V3", "2": "GND"})

    # --- battery measurement: switched divider, GPIO37 high = on, ADC on GPIO1 (x4.9 as Heltec V3)
    b.add("Q2", SOT23, "DMG2305UX", "DMG2305UX-7", (51.5, 33.5), 0, {"1": "Q2_G", "2": "VBATP", "3": "VDIV"})
    b.add("Q3", SOT23, "2N7002", "2N7002-7-F", (51.5, 37.5), 0, {"1": "DIV_EN", "2": "GND", "3": "Q2_G"})
    b.add("R6", R0603, "100k", "RC0603FR-07100KL", (47.5, 36.4), 0, {"1": "VBATP", "2": "Q2_G"})
    b.add("R7", R0603, "100k", "RC0603FR-07100KL", (47.5, 38.4), 0, {"1": "DIV_EN", "2": "GND"})
    b.add("R8", R0603, "390k", "RC0603FR-07390KL", (47.5, 40.4), 0, {"1": "VDIV", "2": "ADC_BAT"})
    b.add("R9", R0603, "100k", "RC0603FR-07100KL", (43.6, 40.4), 0, {"1": "ADC_BAT", "2": "GND"})

    # --- keypad: membrane keys switch the GPIO to 3V3; 100R + TVS per line; internal pull-downs in firmware
    b.add("J2", "Connector_PinHeader_2.54mm:PinHeader_1x06_P2.54mm_Vertical", "KEYPAD", "Membrane tail, 2.54 mm", (20.0, 3.2), 90, {
        "1": "3V3", "2": "KEY1_C", "3": "KEY2_C", "4": "KEY3_C", "5": "KEY4_C", "6": "GND"})
    for i, (net, gp) in enumerate((("KEY1_C", "KEY_EMERG"), ("KEY2_C", "KEY_NURSE"),
                                   ("KEY3_C", "KEY_FOOD"), ("KEY4_C", "KEY_CLEAN"))):
        x = 20.0 + 2.54 * (i + 1)
        b.add(f"D{i + 1}", "Diode_SMD:D_SOD-323", "ESD 3.3V", "PESD3V3L1BA", (x, 7.2), 90, {"1": net, "2": "GND"})
        b.add(f"R{12 + i}", R0603, "100R", "RC0603FR-07100RL", (36.5 + 3.2 * i, 8.2), 0, {"1": net, "2": gp})

    # --- LEDs (light pipes to the front panel)
    b.add("D5", "LED_SMD:LED_0603_1608Metric", "GREEN", "LTST-C191KGKT", (44.0, 32.3), 0, {"1": "GND", "2": "LEDG_A"})
    b.add("R16", R0603, "1k", "RC0603FR-071KL", (47.5, 32.3), 0, {"1": "LEDG_A", "2": "LED_G"})
    b.add("D6", "LED_SMD:LED_0603_1608Metric", "RED", "LTST-C191KRKT", (44.0, 34.3), 0, {"1": "GND", "2": "LEDR_A"})
    b.add("R17", R0603, "1k", "RC0603FR-071KL", (47.5, 34.3), 0, {"1": "LEDR_A", "2": "LED_R"})

    # --- optional buzzer (not fitted by default)
    b.add("LS1", "Buzzer_Beeper:Buzzer_12x9.5RM7.6", "BUZZER", "Magnetic 3V 12mm", (21.5, 21.0), 0,
          {"1": "3V3", "2": "BUZ_D"}, dnp=True)
    b.add("Q4", SOT23, "2N7002", "2N7002-7-F", (34.6, 24.0), 0, {"1": "BUZ_G", "2": "GND", "3": "BUZ_D"}, dnp=True)
    b.add("R18", R0402, "100R", "RC0402FR-07100RL", (34.6, 27.0), 0, {"1": "BUZ", "2": "BUZ_G"}, dnp=True)
    b.add("R19", R0402, "100k", "RC0402FR-07100KL", (34.6, 28.4), 0, {"1": "BUZ_G", "2": "GND"}, dnp=True)
    b.add("D7", "Diode_SMD:D_SOD-323", "BAT54WS", "BAT54WS-7-F", (34.6, 29.9), 0, {"1": "3V3", "2": "BUZ_D"}, dnp=True)

    # --- programming and test
    b.add("J3", "Connector:Tag-Connect_TC2030-IDC-NL_2x03_P1.27mm_Vertical", "TC2030-NL", "Tag-Connect TC2030-IDC-NL",
          (57.0, 37.5), 0, {"1": "3V3", "2": "TXD0", "3": "RXD0", "4": "EN", "5": "IO0", "6": "GND"})
    tp = "TestPoint:TestPoint_Pad_D1.0mm"
    b.add("TP1", tp, "USB_D-", "", (41.8, 3.5), 0, {"1": "USB_DN"})
    b.add("TP2", tp, "USB_D+", "", (44.3, 3.5), 0, {"1": "USB_DP"})
    b.add("TP3", tp, "3V3", "", (36.8, 3.5), 0, {"1": "3V3"})
    b.add("TP4", tp, "GND", "", (39.3, 3.5), 0, {"1": "GND"})
    b.add("TP5", tp, "VBAT", "", (8.5, 29.0), 0, {"1": "VBATP"})

    mh = "MountingHole:MountingHole_2.7mm_M2.5"
    b.add("H1", mh, "M2.5", "", (3.2, 3.2))
    b.add("H2", mh, "M2.5", "", (60.8, 3.2))
    b.add("H3", mh, "M2.5", "", (3.2, 30.5))
    b.add("H4", mh, "M2.5", "", (33.5, 39.0))

    # no top-layer copper under the module bodies (only their own pads); exposed pad of U1 left open
    f = ["F.Cu"]
    b.keepout_rects += [(39.8, 13.3, 46.44, 28.7, f), (51.14, 13.3, 57.9, 28.7, f),
                        (46.44, 13.3, 51.14, 17.15, f), (46.44, 21.85, 51.14, 28.7, f),
                        (6.3, 15.4, 17.3, 23.6, f)]
    b.texts += [(32.0, 18.0, "CareConnect CC-PB-01", 1.6, "B.SilkS"),
                (32.0, 21.0, "Patient call button  Rev 0.1", 1.1, "B.SilkS"),
                (32.0, 23.5, "4L 1.6mm ENIG", 1.0, "B.SilkS")]
    return b
