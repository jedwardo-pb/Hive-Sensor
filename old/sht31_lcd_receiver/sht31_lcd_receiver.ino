#include <Wire.h>
#include <SPI.h>
#include <Adafruit_SSD1306.h>
#include <Adafruit_GFX.h>
#include <RadioLib.h>

// Define the OLED display
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_RESET -1

// LoRa radio must match the transmitter's settings
#define LORA_FREQUENCY_MHZ 915.0

// Create OLED display object
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

// Create SX1262 LoRa radio object on the onboard LoRa SPI pins
SX1262 radio = new Module(SS, DIO0, RST_LoRa, BUSY_LoRa);

// Set by the radio's interrupt when a packet has fully arrived
volatile bool receivedFlag = false;

#if defined(ESP8266) || defined(ESP32)
ICACHE_RAM_ATTR
#endif
void setFlag(void) {
  receivedFlag = true;
}

void setup() {
  // Initialize serial communication
  Serial.begin(115200);

  // Power on the onboard OLED (Heltec boards gate peripheral power via Vext)
  pinMode(Vext, OUTPUT);
  digitalWrite(Vext, LOW);
  delay(100);

  // Reset the onboard OLED
  pinMode(RST_OLED, OUTPUT);
  digitalWrite(RST_OLED, LOW);
  delay(20);
  digitalWrite(RST_OLED, HIGH);
  delay(20);

  // Initialize I2C bus on the OLED's dedicated SDA/SCL pins
  Wire.begin(SDA_OLED, SCL_OLED);

  // Initialize the display
  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    Serial.println(F("SSD1306 allocation failed"));
    for (;;);
  }

  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(WHITE);
  display.setCursor(0, 0);
  display.println("LoRa Receiver");
  display.println("Initializing...");
  display.display();

  // Initialize the LoRa radio
  SPI.begin(SCK, MISO, MOSI, SS);
  ConfigLoRa_t loraConfig;
  loraConfig.frequency = LORA_FREQUENCY_MHZ;
  if (radio.begin(loraConfig) != RADIOLIB_ERR_NONE) {
    Serial.println("LoRa radio init failed");
    display.clearDisplay();
    display.setCursor(0, 0);
    display.println("LoRa Error!");
    display.display();
    for (;;);
  }

  radio.setPacketReceivedAction(setFlag);
  if (radio.startReceive() != RADIOLIB_ERR_NONE) {
    Serial.println("LoRa startReceive failed");
    display.clearDisplay();
    display.setCursor(0, 0);
    display.println("LoRa Error!");
    display.display();
    for (;;);
  }

  display.clearDisplay();
  display.setCursor(0, 0);
  display.println("Waiting for data...");
  display.display();
}

void loop() {
  if (!receivedFlag) {
    return;
  }
  receivedFlag = false;

  String payload;
  int state = radio.readData(payload);

  // Radio must go back into listening mode after every read
  radio.startReceive();

  if (state != RADIOLIB_ERR_NONE) {
    Serial.print("LoRa: read failed, code ");
    Serial.println(state);
    return;
  }

  Serial.println("LoRa: received \"" + payload + "\"");

  float temperature, humidity;
  if (sscanf(payload.c_str(), "T:%f,H:%f", &temperature, &humidity) != 2) {
    Serial.println("LoRa: malformed payload");
    return;
  }

  float rssi = radio.getRSSI();

  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(WHITE);
  display.setCursor(0, 0);

  display.println("Temperature:");
  display.print(temperature);
  display.println(" *C");

  display.setCursor(0, 30);
  display.println("Humidity:");
  display.print(humidity);
  display.println(" %");

  display.setCursor(0, 56);
  display.print("RSSI: ");
  display.print(rssi);
  display.println(" dBm");

  display.display();
}
