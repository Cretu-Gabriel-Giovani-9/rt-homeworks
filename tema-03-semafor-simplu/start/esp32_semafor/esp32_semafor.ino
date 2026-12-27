// Semafor pentru pietoni pe ESP32-C3: taskuri FreeRTOS, mutex, ISR și coadă.
// Gata implementate în connection.h/.cpp și config.h: Wi-Fi, SNTP, MQTT.
//
// Placa: ESP32C3 Dev Module, USB CDC On Boot: Enabled. Serial Monitor: 115200 baud.

#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>

#include "config.h"
#include "connection.h"

// Fazele și culorile, cu numele din mesajul "lights".
enum Phase { CAR_GREEN, CAR_YELLOW, ALL_RED, PED_GREEN };
const char* const PHASE_NAMES[] = {"CAR_GREEN", "CAR_YELLOW", "ALL_RED", "PED_GREEN"};

enum Light { RED, YELLOW, GREEN };
const char* const LIGHT_NAMES[] = {"RED", "YELLOW", "GREEN"};

// Starea semaforului, scrisă și citită de mai multe taskuri (protejată de mutex).
struct State {
    Phase phase;
    uint32_t entered_ms;   // millis() la intrarea în faza curentă
    bool ped_request;      // lampa AȘTEPTAȚI
};
State state;
SemaphoreHandle_t state_mutex;

// Un element al cozii butonului: momentul sosirii apăsării.
struct Press {
    TickType_t ticks;
};
QueueHandle_t button_queue;

// TASK DE CONTROL: decide când se schimbă faza. Nu publică nimic.
void control_task(void*) {
    TickType_t last = xTaskGetTickCount();
    for (;;) {
        xSemaphoreTake(state_mutex, portMAX_DELAY);
        uint32_t now = millis();
        uint32_t elapsed = now - state.entered_ms;
        bool changed = false;

        switch (state.phase) {
            case CAR_GREEN:
                if (elapsed >= CAR_GREEN_MIN_MS && state.ped_request) {
                    state.phase = CAR_YELLOW;
                    changed = true;
                }
                break;
            case CAR_YELLOW:
                if (elapsed >= CAR_YELLOW_MS) {
                    state.phase = ALL_RED;
                    changed = true;
                }
                break;
            case ALL_RED:
                if (elapsed >= ALL_RED_MS) {
                    state.phase = PED_GREEN;
                    state.ped_request = false;  // pietonii primesc ce au cerut
                    changed = true;
                }
                break;
            case PED_GREEN:
                if (elapsed >= PED_GREEN_MS) {
                    state.phase = CAR_GREEN;
                    changed = true;
                }
                break;
        }
        if (changed) state.entered_ms = now;
        Phase current = state.phase;
        xSemaphoreGive(state_mutex);

        if (changed) {
            Serial.printf("[control] faza: %s\n", PHASE_NAMES[current]);
        }
        xTaskDelayUntil(&last, pdMS_TO_TICKS(CONTROL_PERIOD_MS));
    }
}

// TASK DE IEȘIRE: stabilește lămpile și publică "lights".
void output_task(void*) {
    TickType_t last = xTaskGetTickCount();
    for (;;) {
        xSemaphoreTake(state_mutex, portMAX_DELAY);
        State s = state;
        uint32_t now = millis();
        xSemaphoreGive(state_mutex);

        uint32_t elapsed = now - s.entered_ms;

        Light cars = RED, peds = RED;
        switch (s.phase) {
            case CAR_GREEN:  cars = GREEN;  peds = RED;   break;
            case CAR_YELLOW: cars = YELLOW; peds = RED;   break;
            case ALL_RED:    cars = RED;    peds = RED;   break;
            case PED_GREEN:  cars = RED;    peds = GREEN; break;
        }

        // Secunde rămase pentru pietoni, rotunjite în sus; 0 în celelalte faze.
        uint32_t secunde = 0;
        if (s.phase == PED_GREEN && elapsed < PED_GREEN_MS) {
            secunde = (PED_GREEN_MS - elapsed + 999) / 1000;
        }

        char buf[128];
        snprintf(buf, sizeof(buf), "%s;%lld;%s;%s;%s;%d;%u",
                 DEVICE_ID,
                 (long long)epoch_ms(),
                 PHASE_NAMES[s.phase],
                 LIGHT_NAMES[cars],
                 LIGHT_NAMES[peds],
                 s.ped_request ? 1 : 0,
                 (unsigned)secunde);
        mqtt_publish("lights", buf);

        digitalWrite(LED_PIN, s.ped_request ? LOW : HIGH);  // LED aprins pe LOW

        xTaskDelayUntil(&last, pdMS_TO_TICKS(OUTPUT_PERIOD_MS));
    }
}

// TASK SPORADIC: primește apăsările și respinge cele prea dese.
void button_task(void*) {
    Press p;
    bool have_last = false;
    TickType_t last_accepted = 0;
    const TickType_t min_gap = pdMS_TO_TICKS(MIN_INTERARRIVAL_MS);

    for (;;) {
        if (xQueueReceive(button_queue, &p, portMAX_DELAY) != pdTRUE) continue;

        // Diferență fără semn: corectă și la depășirea contorului de ticks.
        if (have_last && (TickType_t)(p.ticks - last_accepted) < min_gap) {
            Serial.println("[buton] respinsă: prea repede");
            continue;
        }
        have_last = true;
        last_accepted = p.ticks;

        xSemaphoreTake(state_mutex, portMAX_DELAY);
        state.ped_request = true;
        xSemaphoreGive(state_mutex);

        Serial.println("[buton] cerere pietoni înregistrată");
    }
}

// ISR: scurtă, doar pune apăsarea în coadă.
void IRAM_ATTR button_isr(void) {
    Press p = {xTaskGetTickCountFromISR()};
    BaseType_t woken = pdFALSE;
    xQueueSendFromISR(button_queue, &p, &woken);
    portYIELD_FROM_ISR(woken);
}

// Apelată de clientul MQTT pentru fiecare comandă primită.
void command_received(const char* text) {
    Serial.printf("[mqtt] comandă primită: %s\n", text);
    if (strcmp(text, "BUTTON") == 0) {
        Press p = {xTaskGetTickCount()};
        xQueueSend(button_queue, &p, 0);  // timeout 0: nu blochează
    }
}

void setup() {
    Serial.begin(115200);
    // Fără așteptare la scriere: fără Serial Monitor deschis, fiecare
    // Serial.printf() ar bloca taskul până la 2 s.
    Serial.setTxTimeoutMs(0);
    uint32_t t = millis();
    while (!Serial && millis() - t < 3000) delay(10);
    delay(200);
    Serial.println();
    Serial.printf("=== tema 03: STUDENT %s, DEVICE_ID %s ===\n", STUDENT, DEVICE_ID);

    pinMode(LED_PIN, OUTPUT);
    digitalWrite(LED_PIN, HIGH);  // LED stins
    pinMode(BUTTON_PIN, INPUT_PULLUP);

    wifi_connect();
    time_sync();

    // Starea și coada trebuie create înainte de mqtt_start().
    state.phase = CAR_GREEN;
    state.entered_ms = millis();
    state.ped_request = false;
    state_mutex = xSemaphoreCreateMutex();
    button_queue = xQueueCreate(8, sizeof(Press));

    mqtt_start();

    // Prioritate mai mare = rulează primul. Periodicele: Rate Monotonic
    // (control 100 ms > ieșire 500 ms). Butonul e sporadic și scurt.
    xTaskCreate(button_task,  "button",  4096, NULL, 6, NULL);
    xTaskCreate(control_task, "control", 4096, NULL, 5, NULL);
    xTaskCreate(output_task,  "output",  4096, NULL, 4, NULL);

    attachInterrupt(digitalPinToInterrupt(BUTTON_PIN), button_isr, FALLING);
}

void loop() {
    delay(1000);  // totul se face în taskuri
}