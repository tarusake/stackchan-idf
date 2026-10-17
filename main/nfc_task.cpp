// SPDX-FileCopyrightText: 2026 tarusake
// SPDX-License-Identifier: BSL-1.0

#include "nfc_task.hpp"

#include <cstdio>
#include <memory>
#include <string>

#include <M5Unified.h>
#include <M5UnitUnified.h>
#include <M5UnitUnifiedNFC.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "avatar/expression.hpp"

namespace stackchan::app {

namespace {

constexpr const char* kTag = "nfc";
constexpr std::uint32_t kPollPeriodMs = 120;
constexpr std::uint32_t kPollRetryDelayMs = 15;
constexpr std::uint16_t kJticSystemCodes[] = {
    0x0003, // Suica, PASMO, ICOCA, PiTaPa, TOICA, ...
    m5::nfc::f::system_code_wildcard,
};
constexpr std::uint16_t kServiceBalance = 0x008B;
constexpr std::uint16_t kMaxSuicaBalanceYen = 20000;
constexpr std::uint16_t kLowBalanceYen = 1000;
constexpr std::uint16_t kHappyBalanceYen = 5000;
constexpr std::uint8_t kPollingAttempts = 3;
constexpr int kTouchBeepHz = 3000;
constexpr int kTouchBeepMs = 20;

using m5::nfc::f::RequestCode;
using m5::nfc::f::TimeSlot;
using m5::nfc::f::block_t;

struct NfcTaskContext {
    SharedState* state;
};

std::uint16_t parse_balance_yen(const std::uint8_t buf[16])
{
    // M5Unit-NFC JapanTransportationICCard example: balance service 0x008B,
    // block 0, bytes 11..12 little-endian.
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(buf[12]) << 8) | buf[11]);
}

void append_under_10000_reading(std::string& out, std::uint16_t value)
{
    constexpr const char* kDigit[] = {
        "", "いち", "に", "さん", "よん", "ご", "ろく", "なな", "はち", "きゅう",
    };
    if (value == 0) {
        out += "ぜろ";
        return;
    }

    const int thousands = value / 1000;
    const int hundreds = (value / 100) % 10;
    const int tens = (value / 10) % 10;
    const int ones = value % 10;

    if (thousands > 0) {
        switch (thousands) {
        case 1: out += "せん"; break;
        case 3: out += "さんぜん"; break;
        case 8: out += "はっせん"; break;
        default: out += kDigit[thousands]; out += "せん"; break;
        }
    }
    if (hundreds > 0) {
        switch (hundreds) {
        case 1: out += "ひゃく"; break;
        case 3: out += "さんびゃく"; break;
        case 6: out += "ろっぴゃく"; break;
        case 8: out += "はっぴゃく"; break;
        default: out += kDigit[hundreds]; out += "ひゃく"; break;
        }
    }
    if (tens > 0) {
        if (tens > 1) out += kDigit[tens];
        out += "じゅう";
    }
    if (ones > 0) {
        out += kDigit[ones];
    }
}

std::string balance_speech_reading(std::uint16_t balance_yen)
{
    if (balance_yen == 0) {
        return "ざんだかは、ぜろ、えんです";
    }

    std::string reading = "ざんだかは、";
    const std::uint16_t man = balance_yen / 10000;
    const std::uint16_t rest = balance_yen % 10000;
    if (man > 0) {
        append_under_10000_reading(reading, man);
        reading += "まん";
        if (rest > 0) append_under_10000_reading(reading, rest);
    } else {
        append_under_10000_reading(reading, rest);
    }
    reading += "えんです";
    return reading;
}

avatar::Expression expression_for_balance(std::uint16_t balance_yen)
{
    if (balance_yen == 0) {
        return avatar::Expression::Sad;
    }
    if (balance_yen < kLowBalanceYen) {
        return avatar::Expression::Doubt;
    }
    if (balance_yen >= kHappyBalanceYen) {
        return avatar::Expression::Happy;
    }
    return avatar::Expression::Neutral;
}

bool poll_transport_card(m5::nfc::NFCLayerF& nfc_f, m5::nfc::f::PICC& out_picc)
{
    for (std::uint8_t attempt = 0; attempt < kPollingAttempts; ++attempt) {
        for (const std::uint16_t system_code : kJticSystemCodes) {
            m5::nfc::f::PICC picc{};
            if (nfc_f.polling(picc, system_code, RequestCode::SystemCode, TimeSlot::Slot1)) {
                // Direct polling does not classify the card. Mark it as standard
                // private FeliCa so NFCLayerF::activate/read can use the PICC.
                picc.type = m5::nfc::f::Type::FeliCaStandard;
                picc.format = m5::nfc::f::format_private;
                out_picc = picc;
                return true;
            }
            vTaskDelay(pdMS_TO_TICKS(kPollRetryDelayMs));
        }
    }
    out_picc = {};
    return false;
}

void nfc_task_entry(void* arg)
{
    std::unique_ptr<NfcTaskContext> ctx{static_cast<NfcTaskContext*>(arg)};
    SharedState& state = *ctx->state;

    m5::unit::UnitUnified units;
    m5::unit::UnitST25R3916 unit{};
    auto cfg = unit.config();
    cfg.mode = m5::nfc::NFC::F;
    unit.config(cfg);

    if (!units.add(unit, m5::In_I2C) || !units.begin()) {
        ESP_LOGW(kTag, "UnitNFC/ST25R3916 begin failed at I2C 0x%02X", unit.address());
        vTaskDelete(nullptr);
        return;
    }

    m5::nfc::NFCLayerF nfc_f{unit};
    ESP_LOGI(kTag, "UnitNFC/ST25R3916 ready at I2C 0x%02X (NFC-F)", unit.address());
    ESP_LOGI(kTag, "%s", units.debugInfo().c_str());

    bool waiting_for_card_release = false;

    for (;;) {
        units.update();

        m5::nfc::f::PICC picc{};
        if (!poll_transport_card(nfc_f, picc)) {
            waiting_for_card_release = false;
            vTaskDelay(pdMS_TO_TICKS(kPollPeriodMs));
            continue;
        }

        if (waiting_for_card_release) {
            vTaskDelay(pdMS_TO_TICKS(kPollPeriodMs));
            continue;
        }

        if (!nfc_f.activate(picc)) {
            ESP_LOGW(kTag, "activate failed");
            (void)nfc_f.deactivate();
            vTaskDelay(pdMS_TO_TICKS(kPollPeriodMs));
            continue;
        }
        std::uint16_t key_version{};
        bool read_ok = false;
        std::uint16_t balance_yen = 0;
        if (!nfc_f.requestService(key_version, kServiceBalance) ||
            key_version == m5::nfc::f::KEY_VERSION_NONE) {
            ESP_LOGW(kTag, "balance service 0x%04X not available", kServiceBalance);
        } else {
            std::uint8_t buf[16]{};
            if (nfc_f.read16(buf, block_t{0}, kServiceBalance)) {
                balance_yen = parse_balance_yen(buf);
                if (balance_yen <= kMaxSuicaBalanceYen) {
                    read_ok = true;
                } else {
                    ESP_LOGW(kTag, "invalid balance %u yen exceeds Suica max %u yen",
                             static_cast<unsigned>(balance_yen),
                             static_cast<unsigned>(kMaxSuicaBalanceYen));
                }
            } else {
                ESP_LOGW(kTag, "balance read failed");
            }
        }

        if (!nfc_f.deactivate()) {
            ESP_LOGW(kTag, "deactivate failed");
        }

        if (read_ok) {
            char msg[64];
            std::snprintf(msg, sizeof(msg), "Suica 残高: %u円",
                          static_cast<unsigned>(balance_yen));
            ESP_LOGI(kTag, "%s", msg);
            M5.Speaker.tone(kTouchBeepHz, kTouchBeepMs);
            waiting_for_card_release = true;
            state.set_balloon_text(msg, 5000);
            state.face.expression.store(static_cast<int>(expression_for_balance(balance_yen)),
                                   std::memory_order_relaxed);
            const std::string speech_reading = balance_speech_reading(balance_yen);
            ESP_LOGI(kTag, "speech: %s", speech_reading.c_str());
            state.set_nfc_speech(speech_reading);
        }
        vTaskDelay(pdMS_TO_TICKS(kPollPeriodMs));
    }
}

} // namespace

void start_nfc_task(SharedState& state)
{
    auto* ctx = new NfcTaskContext{&state};
    BaseType_t ok = xTaskCreatePinnedToCore(
        nfc_task_entry, "nfc", 6144, ctx, tskIDLE_PRIORITY + 1, nullptr, 0);
    if (ok != pdPASS) {
        ESP_LOGE(kTag, "failed to create nfc task");
        delete ctx;
    }
}

} // namespace stackchan::app
