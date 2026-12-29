#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_RESET -1
#define SCREEN_ADDRESS 0x3C

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

const unsigned long UPDATE_INTERVAL = 500;
unsigned long lastDrawTime = 0;

String cpuFreq = "--";
String cpuTemp = "--";
String gpuTemp = "--";
String vramUsed = "--";
String ramUsed = "--";

String serialBuffer = "";

void parseTelemetryLine(const String &line) {
  int idx[4];
  int from = 0;
  for (int i = 0; i < 4; i++) {
    idx[i] = line.indexOf(';', from);
    if (idx[i] == -1) return;
    from = idx[i] + 1;
  }

  String p0 = line.substring(0, idx[0]);
  String p1 = line.substring(idx[0] + 1, idx[1]);
  String p2 = line.substring(idx[1] + 1, idx[2]);
  String p3 = line.substring(idx[2] + 1, idx[3]);
  String p4 = line.substring(idx[3] + 1);

  p0.trim();
  p1.trim();
  p2.trim();
  p3.trim();
  p4.trim();

  if (p0.length() > 0) cpuFreq = p0;
  if (p1.length() > 0) cpuTemp = p1;
  if (p2.length() > 0) gpuTemp = p2;
  if (p3.length() > 0) vramUsed = p3;
  if (p4.length() > 0) ramUsed = p4;
}

void readSerialTelemetry() {
  while (Serial.available() > 0) {
    char c = (char)Serial.read();
    if (c == '\n') {
      serialBuffer.trim();
      if (serialBuffer.length() > 0) {
        parseTelemetryLine(serialBuffer);
      }
      serialBuffer = "";
    } else if (c != '\r') {
      serialBuffer += c;
      if (serialBuffer.length() > 110) {
        serialBuffer = "";
      }
    }
  }
}

void drawTelemetryScreen() {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.cp437(true);

  // Верхняя строка (размер 2, высота 16 px): температуры CPU и GPU
  // Например: "C64 G52"
  display.setTextSize(2);
  display.setCursor(0, 0);
  display.print(F("C"));
  display.print(cpuTemp);
  display.print(F(" G"));
  display.print(gpuTemp);

  // Средняя зона (размер 1, высота 8 px): частота CPU, VRAM и RAM
  display.setTextSize(1);
  display.setCursor(0, 20);
  display.print(F("CPU: "));
  display.print(cpuFreq);
  display.println(F(" MHz"));

  display.setCursor(0, 32);
  display.print(F("VRAM: "));
  display.println(vramUsed);

  display.setCursor(0, 44);
  display.print(F("RAM:  "));
  display.println(ramUsed);

  // Буква 'R' в правом нижнем углу (128 - 6 = 122, 64 - 8 = 56)
  display.setCursor(122, 56);
  display.print('R');

  display.display();
}

void setup() {
  Serial.begin(115200);
  delay(300);

  if (!display.begin(SSD1306_SWITCHCAPVCC, SCREEN_ADDRESS)) {
    for (;;) {}
  }

  display.clearDisplay();
  drawTelemetryScreen();
}

void loop() {
  readSerialTelemetry();

  unsigned long now = millis();
  if (now - lastDrawTime >= UPDATE_INTERVAL) {
    lastDrawTime = now;
    drawTelemetryScreen();
  }
}
