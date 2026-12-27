#include <Wire.h>
#include <SPI.h>
#include <Adafruit_SSD1306.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SHT31.h>
#include <RadioLib.h>

// Define the OLED display
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_RESET -1

// LoRa radio must match the receiver's settings
#define LORA_FREQUENCY_MHZ 915.0
#define LORA_TX_INTERVAL_MS 10000

// Create OLED display object
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

// Create SHT31 sensor object on the Wire1 bus
Adafruit_SHT31 sht31 = Adafruit_SHT31(&Wire1);

// Create SX1262 LoRa radio object on the onboard LoRa SPI pins
SX1262 radio = new Module(SS, DIO0, RST_LoRa, BUSY_LoRa);

unsigned long lastTxTime = 0;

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

  // Initialize a second I2C bus for the SHT31 on GPIO5 (SDA) / GPIO6 (SCL)
  Wire1.begin(5, 6);

  // Initialize the display
  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    Serial.println(F("SSD1306 allocation failed"));
    for (;;);
  }

  // Clear the display buffer
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(WHITE);
  display.setCursor(0, 0);

  // Display a startup message
  display.println("SHT31 Sensor");
  display.println("Initializing...");
  display.display();

  // Initialize SHT31 sensor
  if (!sht31.begin(0x44)) {
    Serial.println("Couldn't find SHT31");
    display.clearDisplay();
    display.println("Sensor Error!");
    display.display();
    for (;;);
  }

  // Clear the display after initialization
  display.clearDisplay();

  // Initialize the LoRa radio
  SPI.begin(SCK, MISO, MOSI, SS);
  ConfigLoRa_t loraConfig;
  loraConfig.frequency = LORA_FREQUENCY_MHZ;
  if (radio.begin(loraConfig) != RADIOLIB_ERR_NONE) {
    Serial.println("LoRa radio init failed");
    display.println("LoRa Error!");
    display.display();
    for (;;);
  }
}

void loop() {
  // Read temperature and humidity from SHT31
  float temperature = sht31.readTemperature();
  float humidity = sht31.readHumidity();

  // Check if readings are valid
  if (isnan(temperature) || isnan(humidity)) {
    Serial.println("Failed to read from SHT31 sensor");
    display.clearDisplay();
    display.println("Sensor Error!");
    display.display();

    delay(5000);
    return;
  }

  // Display temperature and humidity on OLED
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

  // Display the information
  display.display();

  // Print to serial monitor for debugging
  Serial.print("Temperature: ");
  Serial.print(temperature);
  Serial.println(" *C");
  Serial.print("Humidity: ");
  Serial.print(humidity);
  Serial.println(" %");

  // Transmit the reading over LoRa every LORA_TX_INTERVAL_MS
  if (millis() - lastTxTime >= LORA_TX_INTERVAL_MS) {
    lastTxTime = millis();

    String payload = "T:" + String(temperature, 2) + ",H:" + String(humidity, 2);
    int state = radio.transmit(payload);
    if (state == RADIOLIB_ERR_NONE) {
      Serial.println("LoRa: transmitted \"" + payload + "\"");
    } else {
      Serial.print("LoRa: transmit failed, code ");
      Serial.println(state);
    }
  }

  delay(2000); // Update every 2 seconds
}
