#include "gt911_touchscreen.h"

#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#include "esphome/core/gpio.h"

#if defined(USE_GT911_AUTO_SLEEP) && defined(USE_ESP32)
#include <driver/gpio.h>
#endif

namespace esphome::gt911 {

ESPHOME_LOG_TAG(TAG, "gt911.touchscreen");

static const uint8_t PRIMARY_ADDRESS = 0x5D;    // default I2C address for GT911
static const uint8_t SECONDARY_ADDRESS = 0x14;  // secondary I2C address for GT911
static const uint8_t GET_TOUCH_STATE[2] = {0x81, 0x4E};
static const uint8_t CLEAR_TOUCH_STATE[3] = {0x81, 0x4E, 0x00};
static const uint8_t GET_TOUCHES[2] = {0x81, 0x4F};
static const uint8_t GET_SWITCHES[2] = {0x80, 0x4D};
static constexpr uint8_t GO_SLEEP[3] = {0x80, 0x40, 0x05};
static const uint8_t GET_MAX_VALUES[2] = {0x80, 0x48};
static const size_t MAX_TOUCHES = 5;  // max number of possible touches reported
static const size_t MAX_BUTTONS = 4;  // max number of buttons scanned

#define ERROR_CHECK(err) \
  if (!this->status_comm_check((err) == i2c::ERROR_OK)) \
    return;

// Reset sequence (Goodix GT911 datasheet): INT held low while RST is released selects address 0x5D, then
// T3 + T4 pass before INT is handed back to the chip as its interrupt output
static constexpr uint32_t RESET_LOW_MS = 10;
static constexpr uint32_t RESET_SETTLE_MS = 5 + 50 + 1;
static constexpr uint32_t WAKE_PULSE_MS = 3;
static constexpr uint32_t WAKE_SETTLE_MS = 60;
static constexpr uint32_t SLEEP_INT_LOW_MS = 5;

void GT911Touchscreen::setup() {
#ifdef USE_GT911_AUTO_SLEEP
  if (this->auto_sleep_)
    this->interrupt_pin_->digital_write(false);  // Preload LOW before GPIO setup releases the hold.
#endif
  if (this->reset_pin_ != nullptr) {
    this->reset_pin_->setup();
    this->reset_pin_->digital_write(false);
    if (this->interrupt_pin_ != nullptr) {
      this->interrupt_pin_->setup();
      this->interrupt_pin_->pin_mode(gpio::FLAG_OUTPUT);
      this->interrupt_pin_->digital_write(false);
    }
    this->set_timeout(RESET_LOW_MS, [this] {
      this->reset_pin_->digital_write(true);
      this->set_timeout(RESET_SETTLE_MS, [this] { this->setup_internal_(); });
    });
    return;
  }
  if (this->wake_on_setup_ && this->interrupt_pin_ != nullptr) {
    // MCU deep sleep does not power-cycle GT911. Wake it before reading configuration.
    this->interrupt_pin_->setup();
    this->interrupt_pin_->pin_mode(gpio::FLAG_OUTPUT);
    this->interrupt_pin_->digital_write(true);
    delay(WAKE_PULSE_MS);
    this->interrupt_pin_->pin_mode(gpio::FLAG_INPUT);
    this->set_timeout(WAKE_SETTLE_MS, [this] { this->setup_internal_(); });
    return;
  }
  this->setup_internal_();
}

void GT911Touchscreen::setup_internal_() {
  // Expander pins must leave output mode too, or the chip cannot drive its interrupt line
  if (this->interrupt_pin_ != nullptr)
    this->interrupt_pin_->pin_mode(gpio::FLAG_INPUT);

  uint8_t data[4];
  i2c::ErrorCode err = this->write(GET_SWITCHES, sizeof(GET_SWITCHES));
  if (err != i2c::ERROR_OK && this->address_ == PRIMARY_ADDRESS) {
    this->address_ = SECONDARY_ADDRESS;
    err = this->write(GET_SWITCHES, sizeof(GET_SWITCHES));
  }
  if (err == i2c::ERROR_OK) {
    err = this->read(data, 1);
    if (err == i2c::ERROR_OK) {
      ESP_LOGD(TAG, "Switches ADDR: 0x%02X DATA: 0x%02X", this->address_, data[0]);

      // data[0] & 1 == 1  =>  controller uses falling edge  =>  active-low
      // data[0] & 1 == 0  =>  controller uses rising  edge  =>  active-high
      bool active_high = !(data[0] & 1);

      if (this->interrupt_pin_ != nullptr) {
        if (this->interrupt_pin_->is_internal()) {
          // Direct MCU pin: attach a hardware interrupt, no polling needed.
          this->attach_interrupt_(static_cast<InternalGPIOPin *>(this->interrupt_pin_),
                                  active_high ? gpio::INTERRUPT_RISING_EDGE : gpio::INTERRUPT_FALLING_EDGE);
          ESP_LOGD(TAG, "Interrupt pin: hardware interrupt, active %s",
                   active_high ? LOG_STR_LITERAL("HIGH") : LOG_STR_LITERAL("LOW"));
        } else {
          // IO expander pin: no hardware interrupt, the touch state is polled.
          ESP_LOGD(TAG, "Interrupt pin: IO expander polling mode, active %s",
                   active_high ? LOG_STR_LITERAL("HIGH") : LOG_STR_LITERAL("LOW"));
        }
      }
    }
  }

  if (this->x_raw_max_ == 0 || this->y_raw_max_ == 0) {
    // no calibration? Attempt to read the max values from the touchscreen.
    if (err == i2c::ERROR_OK) {
      err = this->write(GET_MAX_VALUES, sizeof(GET_MAX_VALUES));
      if (err == i2c::ERROR_OK) {
        err = this->read(data, sizeof(data));
        if (err == i2c::ERROR_OK) {
          this->x_raw_max_ = encode_value_le<uint16_t>(data);
          this->y_raw_max_ = encode_value_le<uint16_t>(&data[2]);
          if (this->swap_x_y_)
            std::swap(this->x_raw_max_, this->y_raw_max_);
        }
      }
    }
    if (!this->setup_check(err == i2c::ERROR_OK, LOG_STR("Calibration error")))
      return;
  }

  if (!this->setup_check(err == i2c::ERROR_OK))
    return;
  this->setup_done_ = true;
  if (this->sleep_requested_) {
    // Complete a request made before initialization outside the setup callback.
    this->defer([this]() { this->sleep(); });
  }
}

void GT911Touchscreen::sleep() {
  this->sleep_requested_ = true;
  if (this->sleeping_ || !this->setup_done_ || this->is_failed())
    return;

  // Stop host activity before taking ownership of INT. setup() would restore
  // the configured pin mode, so it must not be called here.
  this->stop_poller();
  this->cancel_timeout(uint32_t{0});  // Touchscreen's touch-release timeout.
  if (this->interrupt_pin_ != nullptr && this->interrupt_pin_->is_internal())
    static_cast<InternalGPIOPin *>(this->interrupt_pin_)->detach_interrupt();
  this->store_.touched = false;
  if (this->interrupt_pin_ != nullptr) {
    this->interrupt_pin_->digital_write(false);
    this->interrupt_pin_->pin_mode(gpio::FLAG_OUTPUT);
    this->interrupt_pin_->digital_write(false);
  }
  this->send_sleep_command_();
}

void GT911Touchscreen::send_sleep_command_() {
  delay(SLEEP_INT_LOW_MS);
  const i2c::ErrorCode err = this->write(GO_SLEEP, sizeof(GO_SLEEP));
  if (err != i2c::ERROR_OK) {
    ESP_LOGW(TAG, "Sleep write failed (I2C error %d, address 0x%02X); touch stays stopped until restart",
             static_cast<int>(err), this->address_);
    this->status_set_warning();
    return;
  }
  // Keep INT low: a high pulse can wake GT911. A sleeping chip may not ACK again.
  this->sleeping_ = true;
  this->status_clear_warning();
  this->disable_loop();
  ESP_LOGI(TAG, "GT911 sleep command acknowledged; touch polling and interrupts stopped");
}

#ifdef USE_GT911_AUTO_SLEEP
void GT911Touchscreen::on_safe_shutdown() {
  if (!this->auto_sleep_ || !this->setup_done_ || this->is_failed())
    return;
  this->sleep();
  if (!this->sleeping_)
    this->send_sleep_command_();  // INT is already low and the interrupt is detached.
#ifdef USE_ESP32
  if (this->sleeping_) {
    const auto pin = static_cast<InternalGPIOPin *>(this->interrupt_pin_)->get_pin_num();
    const auto err = gpio_hold_en(pin);
    if (err != ESP_OK) {
      ESP_LOGW(TAG, "Could not hold GT911 INT low on GPIO %d: %s", pin, esp_err_to_name(err));
    }
  }
#endif
}
#endif

void GT911Touchscreen::update_touches() {
  this->skip_update_ = true;  // skip send touch events by default, set to false after successful error checks
  if (!this->setup_done_ || this->sleep_requested_) {
    return;
  }

  i2c::ErrorCode err;
  uint8_t touch_state = 0;
  uint8_t data[MAX_TOUCHES + 1][8];  // 8 bytes each for each point, plus extra space for the key byte

  err = this->write(GET_TOUCH_STATE, sizeof(GET_TOUCH_STATE));
  ERROR_CHECK(err);
  err = this->read(&touch_state, 1);
  ERROR_CHECK(err);
  this->write(CLEAR_TOUCH_STATE, sizeof(CLEAR_TOUCH_STATE));
  uint8_t num_of_touches = touch_state & 0x07;

  if ((touch_state & 0x80) == 0 || num_of_touches > MAX_TOUCHES) {
    return;
  }

  err = this->write(GET_TOUCHES, sizeof(GET_TOUCHES));
  ERROR_CHECK(err);
  // num_of_touches is guaranteed to be 0..5. Also read the key data
  err = this->read(data[0], sizeof(data[0]) * num_of_touches + 1);
  ERROR_CHECK(err);

  this->skip_update_ = false;  // All error checks passed, send touch events
  for (uint8_t i = 0; i != num_of_touches; i++) {
    uint16_t id = data[i][0];
    uint16_t x = encode_uint16(data[i][2], data[i][1]);
    uint16_t y = encode_uint16(data[i][4], data[i][3]);
    this->add_raw_touch_position_(id, x, y);
  }
  auto keys = data[num_of_touches][0] & ((1 << MAX_BUTTONS) - 1);
  if (keys != this->button_state_) {
    this->button_state_ = keys;
    for (size_t i = 0; i != MAX_BUTTONS; i++) {
      for (auto *listener : this->button_listeners_)
        listener->update_button(i, (keys & (1 << i)) != 0);
    }
  }
}

void GT911Touchscreen::dump_config() {
  ESP_LOGCONFIG(TAG, "GT911 Touchscreen:");
  LOG_I2C_DEVICE(this);
  LOG_PIN("  Interrupt Pin: ", this->interrupt_pin_);
  LOG_PIN("  Reset Pin: ", this->reset_pin_);
#ifdef USE_GT911_AUTO_SLEEP
  ESP_LOGCONFIG(TAG, "  Auto sleep: %s", YESNO(this->auto_sleep_));
#endif
}

}  // namespace esphome::gt911
