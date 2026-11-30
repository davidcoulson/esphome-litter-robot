#include "litter_robot4.h"
#include "esphome/core/log.h"

namespace esphome::litter_robot4 {

static const char *const TAG = "litter_robot4";

static const char *reg_name(Register reg, char *buf, size_t buf_size) {
  auto *name = register_name(reg);
  if (name)
    return name;
  snprintf(buf, buf_size, "Unknown (0x%02X)", static_cast<uint8_t>(reg));
  return buf;
}

void LitterRobot4Component::setup() {
  if (this->trace_size_ == 0)
    return;
  RAMAllocator<TraceEntry> allocator;  // PSRAM first, internal RAM if there is none
  this->trace_buf_ = allocator.allocate(this->trace_size_);
  if (this->trace_buf_ == nullptr) {
    ESP_LOGW(TAG, "No memory for a %u-frame trace, trace off", this->trace_size_);
    this->trace_size_ = 0;
  }
}

void LitterRobot4Component::trace_(Direction dir, Operation op, Register reg, uint16_t value) {
  if (this->trace_buf_ == nullptr)
    return;
  this->trace_buf_[this->trace_head_] = TraceEntry{millis(), value, static_cast<uint8_t>(dir), static_cast<uint8_t>(op),
                                                   static_cast<uint8_t>(reg)};
  this->trace_head_ = (this->trace_head_ + 1) % this->trace_size_;
  if (this->trace_count_ < this->trace_size_)
    this->trace_count_++;
}

// One line per frame, oldest first: "-12.345 P W 35=0001" = seconds ago, sender (P = PIC, E = ESP),
// operation (R read, W write, r read reply, a write ack), register and value in hex.
void LitterRobot4Component::send_trace(uint16_t fault) {
  static const char OPS[] = "?RWra";
  if (this->trace_buf_ == nullptr) {
    ESP_LOGW(TAG, "Trace is off (trace_frames: 0)");
    return;
  }
  std::string out;
  out.reserve(this->trace_count_ * 20);
  const uint32_t now = millis();
  const uint16_t start = (this->trace_head_ + this->trace_size_ - this->trace_count_) % this->trace_size_;
  for (uint16_t i = 0; i < this->trace_count_; i++) {
    const TraceEntry &e = this->trace_buf_[(start + i) % this->trace_size_];
    const uint32_t ago = now - e.ms;
    char line[40];
    snprintf(line, sizeof(line), "-%u.%03u %c %c %02X=%04X\n", (unsigned) (ago / 1000), (unsigned) (ago % 1000),
             e.dir == DIR_FROM_PIC ? 'P' : 'E', e.op <= OP_WRITE_ACK ? OPS[e.op] : '?', e.reg, e.value);
    out += line;
  }
  ESP_LOGI(TAG, "Sending trace of %u frames (fault 0x%02X)", this->trace_count_, fault);
  this->on_trace_callback_.call(out, fault);
}

void LitterRobot4Component::loop() {
  bool frame_processed = false;
  while (!frame_processed && this->available()) {
    frame_processed = this->parse_byte_(this->read());
  }

  this->check_timeouts_();
}

void LitterRobot4Component::dump_config() {
  ESP_LOGCONFIG(TAG, "Litter Robot 4:");
  ESP_LOGCONFIG(TAG, "  Trace: %u frames", this->trace_size_);
}

void LitterRobot4Component::add_poll_register(Register reg) {
  if (!this->is_poll_register_(reg))
    this->poll_registers_.push_back(reg);
}

void LitterRobot4Component::request_poll() {
  for (auto reg : this->poll_registers_)
    this->queue_register_read(reg);
}

void LitterRobot4Component::queue_register_write(Register reg, uint16_t value) {
  if (reg == REG_PANEL_LOCKOUT) {
    this->panel_lockout_ = value != 0;
    this->relock_tries_ = 0;
  } else if (reg == REG_KEYPAD && this->panel_lockout_) {
    // The PIC ignores simulated presses while the panel is locked, so unlock around the press.
    // All three must fit, otherwise a dropped relock would leave the panel unlocked.
    if (MAX_PENDING - this->pending_count_ < 3) {
      ESP_LOGW(TAG, "Queue full, dropping keypad press");
      return;
    }
    this->push_queue_(OP_WRITE, REG_PANEL_LOCKOUT, 0);
    this->push_queue_(OP_WRITE, reg, value);
    this->push_queue_(OP_WRITE, REG_PANEL_LOCKOUT, 1);
    this->lockout_bypass_pops_ = this->pending_count_;
    this->relock_tries_ = 3;
    return;
  }
  this->push_queue_(OP_WRITE, reg, value);
}

void LitterRobot4Component::push_queue_(Operation op, Register reg, uint16_t value) {
  bool is_write = op == OP_WRITE;
  if (this->pending_count_ >= MAX_PENDING) {
    char name[FORMAT_BUFFER_SIZE];
    ESP_LOGW(TAG, "Queue full, dropping %s for %s (0x%02X)", is_write ? "write" : "read",
             reg_name(reg, name, sizeof(name)), reg);
    return;
  }

  auto &pending_op = this->pending_queue_[this->pending_tail_];
  pending_op.op = op;
  pending_op.reg = reg;
  pending_op.value = value;
  this->pending_tail_ = (this->pending_tail_ + 1) % MAX_PENDING;
  this->pending_count_++;

  if (this->pending_count_ == 1) {
    this->pending_timestamp_ = millis();
    this->send_frame_(op, reg, value);
  }
}

void LitterRobot4Component::send_frame_(Operation op, Register reg, uint16_t value) {
  if (op == OP_READ) {
    char name[FORMAT_BUFFER_SIZE];
    ESP_LOGD(TAG, "ESP queried %s", reg_name(reg, name, sizeof(name)));
  } else if (op == OP_WRITE) {
    char name[FORMAT_BUFFER_SIZE];
    char value_str[FORMAT_BUFFER_SIZE];
    ESP_LOGD(TAG, "ESP set %s to %s", reg_name(reg, name, sizeof(name)),
             format_register_value(reg, value, value_str, sizeof(value_str)));
  }
  uint8_t value_high = static_cast<uint8_t>(value >> 8);
  uint8_t value_low = static_cast<uint8_t>(value & 0xFF);
  uint8_t checksum = (static_cast<uint8_t>(DIR_FROM_ESP) + static_cast<uint8_t>(op) + static_cast<uint8_t>(reg) +
                      value_high + value_low) &
                     0xFF;

  uint8_t frame[FRAME_LENGTH] = {static_cast<uint8_t>(DIR_FROM_ESP),
                                 static_cast<uint8_t>(op),
                                 static_cast<uint8_t>(reg),
                                 value_high,
                                 value_low,
                                 checksum,
                                 FRAME_TERMINATOR};

  this->write_array(frame, FRAME_LENGTH);
  this->trace_(DIR_FROM_ESP, op, reg, value);
}

bool LitterRobot4Component::parse_byte_(uint8_t byte) {
  this->rx_buf_[this->rx_count_++] = byte;

  if (this->rx_count_ < FRAME_LENGTH) {
    return false;
  }

  if (this->rx_buf_[6] == FRAME_TERMINATOR) {
    uint8_t dir = this->rx_buf_[0];
    uint8_t op = this->rx_buf_[1];
    if ((dir == DIR_FROM_PIC || dir == DIR_FROM_ESP) && op >= OP_READ && op <= OP_WRITE_ACK) {
      uint8_t sum = dir + op + this->rx_buf_[2] + this->rx_buf_[3] + this->rx_buf_[4];
      if (sum == this->rx_buf_[5]) {
        uint16_t value = (static_cast<uint16_t>(this->rx_buf_[3]) << 8) | this->rx_buf_[4];
        this->trace_(static_cast<Direction>(dir), static_cast<Operation>(op), static_cast<Register>(this->rx_buf_[2]),
                     value);
        this->handle_frame_(static_cast<Direction>(dir), static_cast<Operation>(op),
                            static_cast<Register>(this->rx_buf_[2]), value);
        this->rx_count_ = 0;
        return true;
      }
    }
  }

  for (uint8_t i = 0; i < FRAME_LENGTH - 1; i++) {
    this->rx_buf_[i] = this->rx_buf_[i + 1];
  }
  this->rx_count_ = FRAME_LENGTH - 1;
  return false;
}

void LitterRobot4Component::handle_frame_(Direction dir, Operation op, Register reg, uint16_t value) {
  if (dir != DIR_FROM_PIC) {
    ESP_LOGD(TAG, "Unexpected direction 0x%02X", dir);
    return;
  }

  if (!this->pic_ready_) {
    this->pic_ready_ = true;
    ESP_LOGD(TAG, "PIC Ready");
    this->set_timeout("init_poll", 500, [this] { this->request_poll(); });
  }

  switch (op) {
    case OP_WRITE:
      this->handle_write_(reg, value);
      break;
    case OP_READ_REPLY:
      this->handle_read_reply_(reg, value);
      break;
    case OP_WRITE_ACK:
      this->handle_write_ack_(reg, value);
      break;
    default:
      ESP_LOGD(TAG, "Unknown operation 0x%02X", op);
      break;
  }
}

void LitterRobot4Component::handle_write_(Register reg, uint16_t value) {
  char name[FORMAT_BUFFER_SIZE];
  char value_str[FORMAT_BUFFER_SIZE];
  ESP_LOGD(TAG, "PIC reported %s as %s", reg_name(reg, name, sizeof(name)),
           format_register_value(reg, value, value_str, sizeof(value_str)));
  this->send_frame_(OP_WRITE_ACK, reg, value);
  this->notify_register_update_(reg, value);
  if (this->pending_count_ > 0 && this->pending_queue_[this->pending_head_].op == OP_WRITE &&
      this->pending_queue_[this->pending_head_].reg == reg) {
    this->pop_queue_();
  }
}

void LitterRobot4Component::handle_read_reply_(Register reg, uint16_t value) {
  if (this->pending_count_ == 0) {
    char name[FORMAT_BUFFER_SIZE];
    char value_str[FORMAT_BUFFER_SIZE];
    ESP_LOGD(TAG, "Unsolicited PIC reply: %s is %s (0x%02X=0x%04X)", reg_name(reg, name, sizeof(name)),
             format_register_value(reg, value, value_str, sizeof(value_str)), reg, value);
    return;
  }

  auto &pending_op = this->pending_queue_[this->pending_head_];
  if (pending_op.op == OP_WRITE) {
    char name[FORMAT_BUFFER_SIZE];
    char value_str[FORMAT_BUFFER_SIZE];
    ESP_LOGW(TAG, "PIC replied %s is %s but a write was expected (0x%02X=0x%04X)", reg_name(reg, name, sizeof(name)),
             format_register_value(reg, value, value_str, sizeof(value_str)), reg, value);
    return;
  }

  if (pending_op.reg != reg) {
    char actual_name[FORMAT_BUFFER_SIZE];
    char expected_name[FORMAT_BUFFER_SIZE];
    char value_str[FORMAT_BUFFER_SIZE];
    ESP_LOGW(TAG, "PIC replied %s is %s but %s was expected (0x%02X=0x%04X vs 0x%02X)",
             reg_name(reg, actual_name, sizeof(actual_name)),
             format_register_value(reg, value, value_str, sizeof(value_str)),
             reg_name(pending_op.reg, expected_name, sizeof(expected_name)), reg, value, pending_op.reg);
    // A late reply to an earlier (timed out) read: the value is real, but it doesn't
    // answer the pending read, so keep waiting for that one.
    this->notify_register_update_(reg, value);
    return;
  }

  char name[FORMAT_BUFFER_SIZE];
  char value_str[FORMAT_BUFFER_SIZE];
  ESP_LOGD(TAG, "PIC replied %s is %s", reg_name(reg, name, sizeof(name)),
           format_register_value(reg, value, value_str, sizeof(value_str)));

  this->notify_register_update_(reg, value);
  this->pop_queue_();
}

void LitterRobot4Component::handle_write_ack_(Register reg, uint16_t value) {
  char name[FORMAT_BUFFER_SIZE];
  char value_str[FORMAT_BUFFER_SIZE];
  ESP_LOGD(TAG, "PIC acknowledged %s as %s", reg_name(reg, name, sizeof(name)),
           format_register_value(reg, value, value_str, sizeof(value_str)));

  if (this->pending_count_ == 0 || this->pending_queue_[this->pending_head_].op != OP_WRITE ||
      this->pending_queue_[this->pending_head_].reg != reg) {
    // Usually a late ack for a write that already timed out: don't pop someone else's
    // operation, but still fetch the register's real value.
    ESP_LOGW(TAG, "Unexpected ack for %s (0x%02X=0x%04X)", reg_name(reg, name, sizeof(name)), reg, value);
    if (this->is_poll_register_(reg))
      this->queue_register_read(reg);
    return;
  }
  this->pop_queue_();

  // Commands share register 0x34 with Robot Status, so an ack of e.g. "start clean" (0x0A)
  // would read as "Clean cycle". Ack values also aren't guaranteed to be what the PIC kept,
  // so read polled registers back for the real state.
  if (reg != REG_ROBOT_STATUS)
    this->notify_register_update_(reg, value);
  if (this->is_poll_register_(reg))
    this->queue_register_read(reg);
}

bool LitterRobot4Component::is_poll_register_(Register reg) const {
  for (auto existing : this->poll_registers_) {
    if (existing == reg)
      return true;
  }
  return false;
}

void LitterRobot4Component::notify_register_update_(Register reg, uint16_t value) {
  if (reg == REG_FAULT_CODE) {
    if (value != FAULT_CLEAR && value != this->last_fault_ && this->trace_buf_ != nullptr) {
      // Wait a moment so the trace also shows what the PIC did right after the fault.
      this->set_timeout("fault_trace", 2000, [this, value] { this->send_trace(value); });
    }
    this->last_fault_ = value;
  }
  if (reg == REG_PANEL_LOCKOUT) {
    // Lockout frames during a bypass are transient; report the user-facing state so the switch doesn't flicker.
    if (this->lockout_bypass_pops_ == 0) {
      if (value == 0 && this->relock_tries_ > 0) {
        // The bypass is over but the panel is still unlocked (relock lost, or popped by a late
        // ack): lock it again. The ack's read-back brings us back here to check.
        this->relock_tries_--;
        ESP_LOGW(TAG, "Panel still unlocked after keypad press, locking again");
        this->push_queue_(OP_WRITE, REG_PANEL_LOCKOUT, 1);
      } else {
        this->relock_tries_ = 0;
        this->panel_lockout_ = value != 0;
      }
    }
    value = this->panel_lockout_;
  }
  this->on_register_update_callback_.call(reg, value);
}

void LitterRobot4Component::pop_queue_() {
  if (this->pending_count_ == 0) {
    return;
  }
  if (this->lockout_bypass_pops_ > 0)
    this->lockout_bypass_pops_--;
  this->pending_head_ = (this->pending_head_ + 1) % MAX_PENDING;
  this->pending_count_--;
  this->pending_attempts_ = 0;

  if (this->pending_count_ > 0) {
    auto &next = this->pending_queue_[this->pending_head_];
    this->pending_timestamp_ = millis();
    this->send_frame_(next.op, next.reg, next.value);
  }
}

void LitterRobot4Component::check_timeouts_() {
  while (this->pending_count_ > 0) {
    auto &pending_op = this->pending_queue_[this->pending_head_];
    if (millis() - this->pending_timestamp_ <= PENDING_TIMEOUT) {
      break;
    }
    bool is_write = pending_op.op == OP_WRITE;
    char name[FORMAT_BUFFER_SIZE];
    // Retry writes so a lost frame can't leave the panel unlocked or drop a setting. Not keypad
    // presses or commands (0x34 start clean/empty/filter, factory reset): the PIC may have acted
    // with only the ack lost, and a repeat would press or run it twice.
    const Register timed_out_reg = pending_op.reg;
    const bool is_command =
        timed_out_reg == REG_KEYPAD || timed_out_reg == REG_ROBOT_STATUS || timed_out_reg == REG_FACTORY_RESET;
    if (is_write && !is_command && this->pending_attempts_ < WRITE_RETRIES) {
      this->pending_attempts_++;
      ESP_LOGW(TAG, "Write for %s timed out, retry %u", reg_name(pending_op.reg, name, sizeof(name)),
               this->pending_attempts_);
      this->pending_timestamp_ = millis();
      this->send_frame_(pending_op.op, pending_op.reg, pending_op.value);
      break;
    }
    ESP_LOGW(TAG, "%s for %s timed out", is_write ? "Write" : "Read",
             reg_name(pending_op.reg, name, sizeof(name)));
    this->pop_queue_();
    // A write that never got through: read the real state so HA doesn't show a relock or a
    // setting that may not have happened.
    if (is_write && this->is_poll_register_(timed_out_reg))
      this->queue_register_read(timed_out_reg);
  }
}

}  // namespace esphome::litter_robot4
