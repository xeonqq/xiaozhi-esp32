#include "rc522_rfid_reader.h"

#include <esp_attr.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstring>

#define TAG "Rc522"

namespace {

// MFRC522 register map (only the registers used here).
constexpr uint8_t kCommandReg = 0x01;
constexpr uint8_t kComIEnReg = 0x02;
constexpr uint8_t kComIrqReg = 0x04;
constexpr uint8_t kErrorReg = 0x06;
constexpr uint8_t kFifoDataReg = 0x09;
constexpr uint8_t kFifoLevelReg = 0x0A;
constexpr uint8_t kBitFramingReg = 0x0D;
constexpr uint8_t kModeReg = 0x11;
constexpr uint8_t kTxControlReg = 0x14;
constexpr uint8_t kTxASKReg = 0x15;
constexpr uint8_t kCollReg = 0x0E;
constexpr uint8_t kRFCfgReg = 0x26;
constexpr uint8_t kTModeReg = 0x2A;
constexpr uint8_t kTPrescalerReg = 0x2B;
constexpr uint8_t kTReloadRegH = 0x2C;
constexpr uint8_t kTReloadRegL = 0x2D;
constexpr uint8_t kVersionReg = 0x37;

// MFRC522 commands.
constexpr uint8_t kPcdIdle = 0x00;
constexpr uint8_t kPcdTransceive = 0x0C;
constexpr uint8_t kPcdSoftReset = 0x0F;

// PICC commands / values.
constexpr uint8_t kPiccReqA = 0x26;
constexpr uint8_t kPiccWupA = 0x52;
constexpr uint8_t kPiccAnticoll = 0x93;
constexpr uint8_t kPiccCascadeLevel2 = 0x95;
constexpr uint8_t kPiccSelect = 0x93;
constexpr uint8_t kPiccHalt = 0x50;
constexpr uint8_t kPiccNvbAnticoll = 0x20;
constexpr uint8_t kPiccNvbSelect = 0x70;
constexpr uint8_t kCascadeTag = 0x88;

// ComIrqReg bits.
constexpr uint8_t kIrqTimer = 0x01;
constexpr uint8_t kIrqErr = 0x02;
constexpr uint8_t kIrqRx = 0x20;
constexpr uint8_t kIrqIdle = 0x10;

// ErrorReg bits: 0 ProtocolErr, 1 ParityErr, 2 CRCErr, 3 CollErr,
// 4 BufferOvfl, 7 WrErr. CollErr is expected while more than one card answers
// at once, so it is checked separately instead of failing every transceive.
constexpr uint8_t kErrorMask = 0x97;

constexpr uint8_t kCommandWaitMask = kIrqRx | kIrqIdle | kIrqTimer | kIrqErr;
constexpr int64_t kCommandTimeoutUs = 50 * 1000;

bool IsValidVersion(uint8_t version) {
    switch (version) {
        case 0x12:  // Some clones
        case 0x82:  // FM17522 clone
        case 0x88:  // FM17522 clone
        case 0x90:  // v0.0
        case 0x91:  // v1.0
        case 0x92:  // v2.0
        case 0xB2:  // Some clones
            return true;
        default:
            return false;
    }
}

std::string ToHex(const uint8_t* data, size_t length) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(length * 2);
    for (size_t i = 0; i < length; ++i) {
        result.push_back(kHex[data[i] >> 4]);
        result.push_back(kHex[data[i] & 0x0F]);
    }
    return result;
}

// ISO/IEC 14443-3 CRC_A (poly 0x8408, preset 0x6363). The two results bytes
// are transmitted LSB first after the data.
uint16_t CrcA(const uint8_t* data, size_t length) {
    uint16_t crc = 0x6363;
    for (size_t i = 0; i < length; ++i) {
        uint8_t byte = static_cast<uint8_t>(data[i] ^ (crc & 0xFF));
        byte = static_cast<uint8_t>(byte ^ (byte << 4));
        crc = static_cast<uint16_t>((crc >> 8) ^ (static_cast<uint16_t>(byte) << 8) ^
                                    (static_cast<uint16_t>(byte) << 3) ^ (byte >> 4));
    }
    return crc;
}

}  // namespace

Rc522RfidReader::Rc522RfidReader(spi_host_device_t host, gpio_num_t cs_pin, gpio_num_t rst_pin,
                                 gpio_num_t irq_pin, uint8_t rx_gain, uint32_t clock_hz)
    : host_(host),
      cs_pin_(cs_pin),
      rst_pin_(rst_pin),
      irq_pin_(irq_pin),
      rx_gain_(rx_gain & 0x07),
      clock_hz_(clock_hz) {}

Rc522RfidReader::~Rc522RfidReader() {
    if (irq_pin_ != GPIO_NUM_NC) {
        gpio_isr_handler_remove(irq_pin_);
    }
    if (device_ != nullptr) {
        spi_bus_remove_device(device_);
        device_ = nullptr;
    }
}

bool Rc522RfidReader::Initialize() {
    if (ready_) {
        return true;
    }

    if (rst_pin_ != GPIO_NUM_NC) {
        gpio_config_t io_config = {};
        io_config.pin_bit_mask = 1ULL << rst_pin_;
        io_config.mode = GPIO_MODE_OUTPUT;
        io_config.pull_up_en = GPIO_PULLUP_DISABLE;
        io_config.pull_down_en = GPIO_PULLDOWN_DISABLE;
        io_config.intr_type = GPIO_INTR_DISABLE;
        ESP_ERROR_CHECK(gpio_config(&io_config));

        // MFRC522 reset is active low.
        gpio_set_level(rst_pin_, 0);
        vTaskDelay(pdMS_TO_TICKS(10));
        gpio_set_level(rst_pin_, 1);
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    spi_device_interface_config_t device_config = {};
    device_config.clock_speed_hz = static_cast<int>(clock_hz_);
    device_config.mode = 0;
    device_config.spics_io_num = cs_pin_;
    // The driver only uses polling transactions, but FreeRTOS rejects a
    // zero-length transaction queue when the SPI device is added.
    device_config.queue_size = 1;
    esp_err_t err = spi_bus_add_device(host_, &device_config, &device_);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to add SPI device: %s", esp_err_to_name(err));
        device_ = nullptr;
        return false;
    }

    if (!SoftReset() || !DetectVersion()) {
        ESP_LOGE(TAG, "MFRC522 did not respond (check wiring and 3.3 V supply)");
        return false;
    }

    // 25 ms timer for REQA/anticollision. Values match the NXP reference driver.
    WriteRegister(kTModeReg, 0x80);
    WriteRegister(kTPrescalerReg, 0xA9);
    WriteRegister(kTReloadRegH, 0x03);
    WriteRegister(kTReloadRegL, 0xE8);

    // Force 100% ASK modulation and use the ISO14443A CRC preset.
    WriteRegister(kTxASKReg, 0x40);
    WriteRegister(kModeReg, 0x3D);

    // Apply the receiver gain before enabling the antenna: some clones latch
    // the analog configuration when the antenna drivers are switched on.
    SetAntennaGain(rx_gain_);
    AntennaOn();
    SetupIrq();

    // Temporary bring-up diagnostics: verify the RF configuration actually
    // stuck. Expected with the default gain 4: TxControl 0x83, RFCfg 0x48,
    // TxASK 0x40, Mode 0x3D, TMode 0x80, TPrescaler 0xA9, reload 0x03E8.
    ESP_LOGI(TAG, "MFRC522 config: TxControl 0x%02X RFCfg 0x%02X TxASK 0x%02X Mode 0x%02X "
                  "TMode 0x%02X TPre 0x%02X Reload 0x%02X%02X",
             ReadRegister(kTxControlReg), ReadRegister(kRFCfgReg), ReadRegister(kTxASKReg),
             ReadRegister(kModeReg), ReadRegister(kTModeReg), ReadRegister(kTPrescalerReg),
             ReadRegister(kTReloadRegH), ReadRegister(kTReloadRegL));

    ready_ = true;
    ESP_LOGI(TAG, "MFRC522 ready (SPI %d MHz)", static_cast<int>(clock_hz_ / 1000000));
    SelfTest();
    return true;
}

void Rc522RfidReader::LogCardDiagnostic(uint16_t atqa) {
    int64_t now = esp_timer_get_time();
    if (now - last_diag_us_ < kDiagLogIntervalUs) {
        return;
    }
    last_diag_us_ = now;
    ESP_LOGW(TAG, "Card in the field (ATQA 0x%04X) but the UID could not be read", atqa);
}

void Rc522RfidReader::LogPollDiagnostic() {
    int64_t now = esp_timer_get_time();
    if (now - last_diag_us_ < kDiagLogIntervalUs) {
        return;
    }
    last_diag_us_ = now;
    // Temporary bring-up diagnostic for the no-PICC case. TxControl/RFCfg
    // show whether the antenna and receiver gain are still configured.
    ESP_LOGW(TAG,
             "No PICC response (ComIrq 0x%02X Error 0x%02X FifoLevel 0x%02X TxControl 0x%02X "
             "RFCfg 0x%02X IRQ=%d edges=%lu)",
             ReadRegister(kComIrqReg), ReadRegister(kErrorReg), ReadRegister(kFifoLevelReg),
             ReadRegister(kTxControlReg), ReadRegister(kRFCfgReg),
             irq_pin_ != GPIO_NUM_NC ? gpio_get_level(irq_pin_) : -1,
             static_cast<unsigned long>(irq_edges_));
}

bool Rc522RfidReader::ReadCard(std::string& uid) {
    if (!ready_) {
        return false;
    }

    uint16_t atqa = 0;
    if (!RequestA(atqa)) {
        if (card_present_ && esp_timer_get_time() - last_seen_us_ > kCardRemoveTimeoutUs) {
            card_present_ = false;
            last_uid_.clear();
        }
        LogPollDiagnostic();
        return false;
    }

    // Cascade level 1. The answer is always five bytes: four UID bytes plus
    // the BCC. A 7-byte UID card puts the cascade tag (0x88) in place of
    // UID3 and continues with a second anticollision round.
    uint8_t buffer[5] = {};
    uint8_t length = 0;
    if (!Anticoll(kPiccAnticoll, buffer, length)) {
        LogCardDiagnostic(atqa);
        return false;
    }

    uint8_t uid_bytes[7] = {};
    uint8_t uid_length = 0;
    if (buffer[0] == kCascadeTag) {
        if ((buffer[0] ^ buffer[1] ^ buffer[2] ^ buffer[3]) != buffer[4]) {
            return false;
        }
        std::memcpy(uid_bytes, &buffer[1], 3);

        // Complete cascade level 1 before starting level 2 anticollision.
        // The result is not fatal: some cards answer level 2 directly.
        Select(kPiccAnticoll, buffer, 4);

        uint8_t level2[5] = {};
        if (!Anticoll(kPiccCascadeLevel2, level2, length)) {
            LogCardDiagnostic(atqa);
            return false;
        }
        if ((level2[0] ^ level2[1] ^ level2[2] ^ level2[3]) != level2[4]) {
            return false;
        }
        std::memcpy(&uid_bytes[3], level2, 4);
        uid_length = 7;
    } else {
        if ((buffer[0] ^ buffer[1] ^ buffer[2] ^ buffer[3]) != buffer[4]) {
            return false;
        }
        std::memcpy(uid_bytes, buffer, 4);
        uid_length = 4;
    }

    last_seen_us_ = esp_timer_get_time();
    std::string current_uid = ToHex(uid_bytes, uid_length);

    // Select before Halt even when the UID is unchanged: HLTA is only accepted
    // in the ACTIVE state, and a card left in READY stops answering WUPA, so
    // the next poll would report "No PICC response" forever.
    if (uid_length == 7) {
        // Selecting happens at the deepest cascade level with its four UID
        // bytes.
        Select(kPiccCascadeLevel2, &uid_bytes[3], 4);
    } else {
        Select(kPiccSelect, uid_bytes, 4);
    }
    Halt();

    if (card_present_ && current_uid == last_uid_) {
        return false;
    }

    card_present_ = true;
    last_uid_ = current_uid;
    uid = std::move(current_uid);
    return true;
}

// Bring-up self-test. Runs once after the antenna is on and reports whether
// the chip can actually hear a tag, independent of the polling path. Each
// attempt logs the raw ComIrq/Error/FIFO state so a failure says whether the
// card answered at all, answered badly, or never saw the field.
//
// On success the card is driven through Select and Halt so it ends in the
// HALT state, which is exactly where a card sits when the polling loop starts.
// Leaving it in ACTIVE or READY would make the first poll fail: HLTA is only
// accepted from ACTIVE, and a card left in READY stops answering WUPA.
void Rc522RfidReader::SelfTest() {
    ESP_LOGI(TAG, "RF self-test: version 0x%02X, TxControl 0x%02X, RFCfg 0x%02X, "
                  "TxASK 0x%02X, Mode 0x%02X",
             ReadRegister(kVersionReg), ReadRegister(kTxControlReg), ReadRegister(kRFCfgReg),
             ReadRegister(kTxASKReg), ReadRegister(kModeReg));

    static constexpr int kAttempts = 3;
    static constexpr int kAttemptIntervalMs = 400;

    for (int attempt = 0; attempt < kAttempts; ++attempt) {
        uint16_t atqa = 0;
        if (RequestA(atqa)) {
            ESP_LOGI(TAG, "RF self-test PASS on attempt %d: ATQA 0x%04X", attempt + 1, atqa);

            // Complete the ISO14443A activation so the card is left halted
            // rather than mid-handshake.
            uint8_t buffer[5] = {};
            uint8_t length = 0;
            if (Anticoll(kPiccAnticoll, buffer, length)) {
                if (buffer[0] == kCascadeTag) {
                    Select(kPiccAnticoll, buffer, 4);
                    uint8_t level2[5] = {};
                    if (Anticoll(kPiccCascadeLevel2, level2, length)) {
                        Select(kPiccCascadeLevel2, level2, 4);
                    }
                } else {
                    Select(kPiccSelect, buffer, 4);
                }
            }
            Halt();
            return;
        }

        uint8_t irq = ReadRegister(kComIrqReg);
        uint8_t error = ReadRegister(kErrorReg);
        uint8_t fifo_level = ReadRegister(kFifoLevelReg);
        ESP_LOGW(TAG,
                 "RF self-test attempt %d/%d: no answer (ComIrq 0x%02X Error 0x%02X "
                 "FifoLevel 0x%02X)",
                 attempt + 1, kAttempts, irq, error, fifo_level);

        if ((error & kErrorMask) != 0) {
            ESP_LOGW(TAG, "RF self-test: receiver reported an error, check antenna and supply");
        }
        if (attempt + 1 < kAttempts) {
            vTaskDelay(pdMS_TO_TICKS(kAttemptIntervalMs));
        }
    }

    ESP_LOGW(TAG,
             "RF self-test FAIL: no 13.56 MHz ISO14443A tag answered in %d attempts. "
             "Check that the tag is 13.56 MHz (not a 125 kHz EM4100 fob), that the module has a "
             "solid 3.3 V supply with 100 uF + 100 nF across 3.3 V/GND, and that the antenna "
             "coil is not shorted or sitting on metal.",
             kAttempts);
}

bool Rc522RfidReader::DetectVersion() {
    uint8_t version = ReadRegister(kVersionReg);
    if (!IsValidVersion(version)) {
        ESP_LOGE(TAG, "Unexpected MFRC522 version 0x%02X", version);
        return false;
    }
    ESP_LOGI(TAG, "MFRC522 firmware version 0x%02X", version);
    return true;
}

bool Rc522RfidReader::SoftReset() {
    WriteRegister(kCommandReg, kPcdSoftReset);
    int64_t deadline = esp_timer_get_time() + kCommandTimeoutUs;
    while (esp_timer_get_time() < deadline) {
        if ((ReadRegister(kCommandReg) & 0x10) == 0) {
            return true;
        }
        esp_rom_delay_us(100);
    }
    return false;
}

void Rc522RfidReader::AntennaOn() {
    uint8_t value = ReadRegister(kTxControlReg);
    if ((value & 0x03) != 0x03) {
        WriteRegister(kTxControlReg, value | 0x03);
    }
}

void Rc522RfidReader::SetAntennaGain(uint8_t gain) {
    // RFCfgReg bits 6:4 select receiver gain; only the lower three bits are valid.
    uint8_t value = ReadRegister(kRFCfgReg);
    value = static_cast<uint8_t>((value & 0x8F) | ((gain & 0x07) << 4));
    WriteRegister(kRFCfgReg, value);
}

void Rc522RfidReader::SetupIrq() {
    if (irq_pin_ == GPIO_NUM_NC) {
        return;
    }

    gpio_config_t irq_config = {};
    irq_config.pin_bit_mask = 1ULL << irq_pin_;
    irq_config.mode = GPIO_MODE_INPUT;
    irq_config.pull_up_en = GPIO_PULLUP_ENABLE;
    irq_config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    irq_config.intr_type = GPIO_INTR_ANYEDGE;
    ESP_ERROR_CHECK(gpio_config(&irq_config));

    // The button component may already own the shared GPIO ISR service.
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "GPIO ISR service unavailable: %s", esp_err_to_name(err));
        return;
    }
    ESP_ERROR_CHECK(gpio_isr_handler_add(irq_pin_, IrqIsrHandler, this));

    // Push-pull IRQ output, forwarding the command-relevant sources
    // (Timer/Err/Idle/Rx/Tx) so the line toggles during each transceive.
    com_ien_value_ = 0x80 | 0x73;
    ESP_LOGI(TAG, "IRQ debugging enabled on GPIO %d", irq_pin_);
}

void IRAM_ATTR Rc522RfidReader::IrqIsrHandler(void* arg) {
    auto* reader = static_cast<Rc522RfidReader*>(arg);
    uint32_t edges = reader->irq_edges_;
    reader->irq_edges_ = edges + 1;
}

bool Rc522RfidReader::RequestA(uint16_t& atqa) {
    auto transceive = [this, &atqa](uint8_t command) -> bool {
        WriteRegister(kCommandReg, kPcdIdle);
        WriteRegister(kComIEnReg, com_ien_value_);
        WriteRegister(kComIrqReg, 0x7F);
        WriteRegister(kFifoLevelReg, 0x80);
        // ValuesAfterColl must be 0 outside bitwise anticollision: with it set
        // the receiver keeps only the bits after a collision, which corrupts
        // the frame whenever more than one card answers.
        ClearRegisterBitMask(kCollReg, 0x80);
        WriteRegister(kFifoDataReg, command);
        WriteRegister(kBitFramingReg, 0x07);

        WriteRegister(kCommandReg, kPcdTransceive);
        SetRegisterBitMask(kBitFramingReg, 0x80);

        bool ok = WaitForCommand(kIrqRx);
        ClearRegisterBitMask(kBitFramingReg, 0x80);
        if (!ok) {
            return false;
        }
        if ((ReadRegister(kErrorReg) & kErrorMask) != 0) {
            return false;
        }
        if (ReadRegister(kFifoLevelReg) != 0x02) {
            return false;
        }

        uint8_t buffer[2] = {};
        ReadFifo(buffer, sizeof(buffer));
        atqa = static_cast<uint16_t>(buffer[0] | (buffer[1] << 8));
        return true;
    };

    // WUPA wakes cards in the IDLE and HALT states, which is what continuous
    // polling needs. Some cards and clones do not answer WUPA reliably, so
    // fall back to REQA (which only wakes IDLE cards).
    return transceive(kPiccWupA) || transceive(kPiccReqA);
}

bool Rc522RfidReader::Anticoll(uint8_t sel_code, uint8_t* buffer, uint8_t& length) {
    WriteRegister(kCommandReg, kPcdIdle);
    WriteRegister(kComIEnReg, com_ien_value_);
    WriteRegister(kComIrqReg, 0x7F);
    WriteRegister(kFifoLevelReg, 0x80);
    ClearRegisterBitMask(kCollReg, 0x80);

    const uint8_t frame[] = {sel_code, kPiccNvbAnticoll};
    WriteFifo(frame, sizeof(frame));
    WriteRegister(kBitFramingReg, 0x00);
    WriteRegister(kCommandReg, kPcdTransceive);
    SetRegisterBitMask(kBitFramingReg, 0x80);

    bool ok = WaitForCommand(kIrqRx);
    ClearRegisterBitMask(kBitFramingReg, 0x80);
    if (!ok) {
        return false;
    }
    if ((ReadRegister(kErrorReg) & kErrorMask) != 0) {
        return false;
    }
    // The anticollision answer is always five bytes: four UID bytes (or the
    // cascade tag plus three UID bytes) and the BCC.
    if (ReadRegister(kFifoLevelReg) != 0x05) {
        return false;
    }

    length = 0x05;
    ReadFifo(buffer, length);
    return true;
}

bool Rc522RfidReader::Select(uint8_t sel_code, const uint8_t* uid, uint8_t length) {
    WriteRegister(kCommandReg, kPcdIdle);
    WriteRegister(kComIEnReg, com_ien_value_);
    WriteRegister(kComIrqReg, 0x7F);
    WriteRegister(kFifoLevelReg, 0x80);

    uint8_t frame[11] = {sel_code, kPiccNvbSelect};
    std::memcpy(&frame[2], uid, length);
    uint8_t bcc = 0;
    for (uint8_t i = 0; i < length; ++i) {
        bcc = static_cast<uint8_t>(bcc ^ uid[i]);
    }
    frame[2 + length] = bcc;
    // SELECT carries a CRC_A after the BCC (the MFRC522 does not append it
    // automatically because TxCRCEn is not enabled).
    uint16_t crc = CrcA(frame, static_cast<size_t>(length) + 3);
    frame[3 + length] = static_cast<uint8_t>(crc & 0xFF);
    frame[4 + length] = static_cast<uint8_t>(crc >> 8);
    WriteFifo(frame, static_cast<size_t>(length) + 5);
    WriteRegister(kBitFramingReg, 0x00);
    WriteRegister(kCommandReg, kPcdTransceive);
    SetRegisterBitMask(kBitFramingReg, 0x80);

    bool ok = WaitForCommand(kIrqRx);
    ClearRegisterBitMask(kBitFramingReg, 0x80);
    return ok && (ReadRegister(kErrorReg) & kErrorMask) == 0;
}

void Rc522RfidReader::Halt() {
    WriteRegister(kCommandReg, kPcdIdle);
    WriteRegister(kComIrqReg, 0x7F);
    WriteRegister(kFifoLevelReg, 0x80);

    const uint8_t frame[] = {kPiccHalt, 0x00};
    WriteFifo(frame, sizeof(frame));
    WriteRegister(kBitFramingReg, 0x00);
    WriteRegister(kCommandReg, kPcdTransceive);
    SetRegisterBitMask(kBitFramingReg, 0x80);
    WaitForCommand(kIrqRx);
    ClearRegisterBitMask(kBitFramingReg, 0x80);
}

bool Rc522RfidReader::WaitForCommand(uint8_t irq_mask) {
    int64_t deadline = esp_timer_get_time() + kCommandTimeoutUs;
    while (esp_timer_get_time() < deadline) {
        uint8_t irq = ReadRegister(kComIrqReg);
        if ((irq & irq_mask) != 0) {
            return true;
        }
        if ((irq & kIrqTimer) != 0) {
            return false;
        }
        esp_rom_delay_us(100);
    }
    return false;
}

uint8_t Rc522RfidReader::ReadRegister(uint8_t reg) {
    // MFRC522 SPI address byte: bit 7 set for reads, bits 6:1 hold the address.
    // Without the read flag the transaction is a write and MISO stays idle.
    uint8_t tx_buffer[2] = {static_cast<uint8_t>(((reg << 1) & 0x7E) | 0x80), 0x00};
    uint8_t rx_buffer[2] = {};
    spi_transaction_t transaction = {};
    transaction.length = sizeof(tx_buffer) * 8;
    transaction.tx_buffer = tx_buffer;
    transaction.rx_buffer = rx_buffer;
    if (spi_device_polling_transmit(device_, &transaction) != ESP_OK) {
        return 0;
    }
    return rx_buffer[1];
}

void Rc522RfidReader::WriteRegister(uint8_t reg, uint8_t value) {
    uint8_t tx_buffer[2] = {static_cast<uint8_t>((reg << 1) & 0x7E), value};
    spi_transaction_t transaction = {};
    transaction.length = sizeof(tx_buffer) * 8;
    transaction.tx_buffer = tx_buffer;
    spi_device_polling_transmit(device_, &transaction);
}

void Rc522RfidReader::ReadFifo(uint8_t* data, size_t length) {
    if (length > 64) {
        length = 64;
    }
    // One FIFO byte per transaction. A multi-byte burst read on this board
    // returns only the first byte and zeroes the rest, at every clock from
    // 100 kHz to 4 MHz, with and without DMA, and for ordinary register
    // bursts too. Byte-wise reads are correct, and at 4 MHz the extra
    // transactions cost microseconds against a 25 ms RF timeout.
    for (size_t i = 0; i < length; ++i) {
        uint8_t tx_buffer[2] = {static_cast<uint8_t>(((kFifoDataReg << 1) & 0x7E) | 0x80), 0x00};
        uint8_t rx_buffer[2] = {};
        spi_transaction_t transaction = {};
        transaction.length = sizeof(tx_buffer) * 8;
        transaction.tx_buffer = tx_buffer;
        transaction.rx_buffer = rx_buffer;
        if (spi_device_polling_transmit(device_, &transaction) != ESP_OK) {
            return;
        }
        data[i] = rx_buffer[1];
    }
}

void Rc522RfidReader::WriteFifo(const uint8_t* data, size_t length) {
    if (length > 64) {
        length = 64;
    }
    uint8_t tx_buffer[65] = {};
    tx_buffer[0] = static_cast<uint8_t>((kFifoDataReg << 1) & 0x7E);
    std::memcpy(&tx_buffer[1], data, length);
    spi_transaction_t transaction = {};
    transaction.length = (length + 1) * 8;
    transaction.tx_buffer = tx_buffer;
    spi_device_polling_transmit(device_, &transaction);
}

void Rc522RfidReader::SetRegisterBitMask(uint8_t reg, uint8_t mask) {
    WriteRegister(reg, static_cast<uint8_t>(ReadRegister(reg) | mask));
}

void Rc522RfidReader::ClearRegisterBitMask(uint8_t reg, uint8_t mask) {
    WriteRegister(reg, static_cast<uint8_t>(ReadRegister(reg) & ~mask));
}
