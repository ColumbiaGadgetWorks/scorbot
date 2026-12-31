#include "robot.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace scorbot {

namespace {
float Clamp(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
float Sign(float v) { return v > 0 ? 1.f : (v < 0 ? -1.f : 0.f); }

// Normalised trapezoid: 25 % accelerate, 50 % cruise, 25 % decelerate.
constexpr float kAccelFrac = 0.25f;
float Profile(float x) {
  x = Clamp(x, 0.f, 1.f);
  const float ta = kAccelFrac, vpk = 1.f / (1.f - ta);
  if (x < ta) return 0.5f * vpk / ta * x * x;
  if (x > 1.f - ta) {
    float r = 1.f - x;
    return 1.f - 0.5f * vpk / ta * r * r;
  }
  return 0.5f * vpk * ta + vpk * (x - ta);
}
}  // namespace

const char* ModeName(Mode m) {
  switch (m) {
    case Mode::kDisabled: return "disabled";
    case Mode::kIdle: return "idle";
    case Mode::kMoving: return "moving";
    case Mode::kJog: return "jog";
    case Mode::kHoming: return "homing";
    case Mode::kCalibrating: return "calibrating";
    case Mode::kTest: return "test";
    case Mode::kFault: return "fault";
    case Mode::kEStop: return "estop";
  }
  return "?";
}

const char* ResultName(Result r) {
  switch (r) {
    case Result::kPending: return "pending";
    case Result::kPass: return "pass";
    case Result::kWarn: return "warn";
    case Result::kFail: return "fail";
    case Result::kSkipped: return "skipped";
  }
  return "?";
}

// ---------------------------------------------------------------------------
// Mapping. Motors 3 and 4 (0-based) drive the bevel-gear differential wrist.
// ER-4u manual, ch. 2: motors 4 and 5 turning opposite ways pitch the wrist,
// the same way rolls it (checked by hand on a real arm: a pitch nod moved the
// two encoders in opposite directions, a roll twist moved both the same way).
// pitch = (m3 - m4) / 2, roll = (m3 + m4) / 2.
// ---------------------------------------------------------------------------
void Robot::motorsToJoints(const float* m, float* j) const {
  j[kBase] = m[0];
  j[kShoulder] = m[1];
  j[kElbow] = m[2];
  j[kPitch] = cfg_.pitch_sign * 0.5f * (m[3] - m[4]);
  j[kRoll] = cfg_.roll_sign * 0.5f * (m[3] + m[4]);
  j[kGripper] = m[5];
}

void Robot::jointsToMotors(const float* j, float* m) const {
  m[0] = j[kBase];
  m[1] = j[kShoulder];
  m[2] = j[kElbow];
  const float p = cfg_.pitch_sign * j[kPitch], r = cfg_.roll_sign * j[kRoll];
  m[3] = r + p;
  m[4] = r - p;
  m[5] = j[kGripper];
}

float Robot::jointCounts(int joint) const {
  float jc[kJoints];
  motorsToJoints(mpos_, jc);
  return jc[joint];
}

float Robot::unitToCounts(int j, float u) const {
  return zero_[j] + (u - cfg_.joint[j].home_pos) * cfg_.joint[j].counts_per_unit;
}

float Robot::countsToUnit(int j, float c) const {
  return cfg_.joint[j].home_pos + (c - zero_[j]) / cfg_.joint[j].counts_per_unit;
}

// ---------------------------------------------------------------------------
// Main loop
// ---------------------------------------------------------------------------
void Robot::update(float dt) {
  readInputs(dt);
  // Hand calibration: record the extent of the switch's pressed region.
  if (hand_j_ >= 0 && hand_j_ < kSwitches && st_.sw[hand_j_]) {
    const float c = jointCounts(hand_j_);
    if (!hand_sw_seen_) hand_sw_lo_ = hand_sw_hi_ = c;
    hand_sw_seen_ = true;
    hand_sw_lo_ = std::min(hand_sw_lo_, c);
    hand_sw_hi_ = std::max(hand_sw_hi_, c);
  }
  if (st_.mode == Mode::kHoming || st_.mode == Mode::kCalibrating || st_.mode == Mode::kTest) runJob(dt);
  control(dt);
  float jc[kJoints];
  motorsToJoints(mpos_, jc);
  for (int j = 0; j < kJoints; ++j) {
    st_.pos[j] = countsToUnit(j, jc[j]);
    st_.target[j] = countsToUnit(j, jtarget_[j]);
  }
}

void Robot::readInputs(float dt) {
  const bool first = first_;
  for (int m = 0; m < kMotors; ++m) {
    int32_t raw = hal_.encoder(m) * cfg_.motor[m].enc_dir;
    st_.counts[m] = raw;
    mpos_[m] = static_cast<float>(raw);
    if (first) {
      mprev_[m] = mpos_[m];
      st_.enc_min[m] = st_.enc_max[m] = raw;
    }
    float v = (mpos_[m] - mprev_[m]) / dt;
    mvel_[m] += 0.05f * (v - mvel_[m]);  // ~20 ms low-pass at 1 kHz
    mprev_[m] = mpos_[m];
    st_.enc_min[m] = std::min(st_.enc_min[m], raw);
    st_.enc_max[m] = std::max(st_.enc_max[m], raw);
    st_.current[m] = hal_.current(m);
  }
  if (first) {  // unhomed: current pose reads as home_pos
    float jc[kJoints];
    motorsToJoints(mpos_, jc);
    for (int j = 0; j < kJoints; ++j) zero_[j] = jtarget_[j] = jc[j];
    first_ = false;
  }
  for (int s = 0; s < kSwitches; ++s) {
    bool on = hal_.homeSwitch(s);
    st_.sw[s] = on;
    if (on) st_.sw_seen_on[s] = true;
    if (!on) st_.sw_seen_off[s] = true;
  }
  // VM present/absent, filtered: a reading must persist kVmLossMs before it
  // counts (here for the UI, and below for the E-stop latch).
  const float ms_now = dt * 1000.f;
  vm_low_ms_ = hal_.motorPowerOk() ? 0.f : vm_low_ms_ + ms_now;
  st_.vm_ok = vm_low_ms_ <= kVmLossMs;
  st_.vm = hal_.motorVolts();
  st_.driver_fault = hal_.driverFault();

  if (st_.enabled) {
    // Act on VM loss and nFAULT only once they persist: a single reading can
    // be a glitch (motor switching noise), and the DRV887x can hold nFAULT low
    // for a moment while its charge pump starts after waking.
    const float ms = dt * 1000.f;
    since_enable_ms_ += ms;
    nfault_ms_ = (st_.driver_fault && since_enable_ms_ > kDriverWakeMs) ? nfault_ms_ + ms : 0.f;
    if (vm_low_ms_ > kVmLossMs) {
      disable();
      st_.mode = Mode::kEStop;
      std::snprintf(st_.fault, sizeof(st_.fault), "motor power lost (E-stop?)");
      return;
    }
    if (nfault_ms_ > kNFaultMs) {
      fault("driver fault (nFAULT)");
      return;
    }
    for (int m = 0; m < kMotors; ++m) {
      // The control loop holds the current under the trip, so a move just slows
      // down. Only a motor that sits at the limit without moving (jam, stall
      // against something) faults.
      const int jm = (m == 3 || m == 4) ? kPitch : m;
      const bool still = std::fabs(mvel_[m]) < 0.5f * cfg_.joint[jm].counts_per_unit;  // < 0.5 deg/s
      if (!std::isnan(st_.current[m]) && st_.current[m] > cfg_.motor[m].trip_a && still)
        oc_ms_[m] += dt * 1000.f;
      else
        oc_ms_[m] = 0;
      // A backstop for current the limit can't bring down, which also covers
      // homing, calibration and the motor test (no following-error check
      // there). Slow enough that the stall check names a jam first.
      if (oc_ms_[m] > cfg_.trip_ms) {
        char buf[48];
        std::snprintf(buf, sizeof(buf), "over-current on motor %d", m + 1);
        fault(buf);
        return;
      }
    }
  }
}

void Robot::control(float dt) {
  if (!st_.enabled) {
    for (int m = 0; m < kMotors; ++m) {
      hal_.setMotor(m, 0);
      st_.duty[m] = 0;
      integ_[m] = 0;
      feed_ = 1.f;
      ilim_[m] = 1.f;
      settled_[m] = false;
      fe_ms_[m] = 0;
    }
    return;
  }
  const bool free_travel = st_.mode == Mode::kCalibrating || st_.mode == Mode::kHoming || st_.mode == Mode::kTest;
  if (free_travel) {
    feed_ = 1.f;
    limp_ = 0;
  }
  st_.limp = limp_;
  // Trajectory or velocity targets in joint counts.
  if (traj_active_) {
    traj_t_ += dt * feed_;
    float s = Profile(traj_t_ / traj_T_);
    for (int j = 0; j < kJoints; ++j) jtarget_[j] = traj_from_[j] + (traj_to_[j] - traj_from_[j]) * s;
    if (traj_t_ >= traj_T_) {
      traj_active_ = false;
      if (st_.mode == Mode::kMoving) st_.mode = Mode::kIdle;
    }
  }
  const uint32_t now = hal_.millis();
  bool any_jog = false;
  for (int j = 0; j < kJoints; ++j) {
    if (st_.mode == Mode::kJog && jvel_[j] != 0 && now > jog_deadline_[j]) jvel_[j] = 0;
    if (limp_ >> j & 1) {  // posed by hand: the target follows the arm
      jtarget_[j] = jointCounts(j);
      jvel_[j] = 0;
      continue;
    }
    if (jvel_[j] != 0) {
      jtarget_[j] += jvel_[j] * dt * (free_travel ? 1.f : feed_);
      any_jog = true;
    }
    const JointConfig& jc = cfg_.joint[j];
    if (st_.homed[j] && !free_travel && !jc.continuous) {
      float ulo, uhi;
      softRange(j, countsToUnit(kShoulder, jtarget_[kShoulder]), ulo, uhi);
      float lo = unitToCounts(j, ulo), hi = unitToCounts(j, uhi);
      if (lo > hi) std::swap(lo, hi);
      float clamped = Clamp(jtarget_[j], lo, hi);
      if (clamped != jtarget_[j]) {
        jtarget_[j] = clamped;
        jvel_[j] = 0;
      }
    }
  }
  if (st_.mode == Mode::kJog && !any_jog) st_.mode = Mode::kIdle;

  // Per-motor PID on motor counts.
  float mtarget[kMotors];
  jointsToMotors(jtarget_, mtarget);
  float worst = 0;  // largest following error, as a fraction of its limit
  for (int m = 0; m < kMotors; ++m) {
    const MotorConfig& mc = cfg_.motor[m];
    const int j = (m == 3 || m == 4) ? kPitch : m;
    // Motor test: directions aren't proven yet, and a motor wired backwards runs
    // away as soon as the position loop holds it. So nothing is held: the motor
    // under test runs open loop, the others get no drive.
    if (st_.mode == Mode::kTest && m != test_motor_) {
      st_.duty[m] = 0;
      hal_.setMotor(m, 0);
      integ_[m] = 0;
      fe_ms_[m] = 0;
      continue;
    }
    if (open_loop_ && m == test_motor_) {
      st_.duty[m] = open_duty_[m];
      hal_.setMotor(m, open_duty_[m] * mc.motor_dir);
      integ_[m] = 0;
      fe_ms_[m] = 0;
      continue;
    }
    if ((m < 3 && (limp_ >> m & 1)) || ((m == 3 || m == 4) && (limp_ & 0x18))) {
      st_.duty[m] = 0;
      hal_.setMotor(m, 0);
      integ_[m] = 0;
      fe_ms_[m] = 0;
      settled_[m] = false;
      continue;
    }
    float e = mtarget[m] - mpos_[m];
    if (settled_[m]) {
    } else if (std::fabs(e) < mc.i_zone)
      integ_[m] = Clamp(integ_[m] + e * dt, -0.5f / std::max(mc.ki, 1e-6f), 0.5f / std::max(mc.ki, 1e-6f));
    else
      integ_[m] = 0;
    float u = mc.kp * e + mc.ki * integ_[m] - mc.kd * mvel_[m];
    float cap = mc.max_duty;
    if (st_.mode == Mode::kCalibrating || st_.mode == Mode::kHoming) cap = std::min(cap, cfg_.calib_duty);
    // Current limit: hold the current a little under the trip by lowering the
    // duty cap; the feed rate below then slows the move to what the motor can do.
    if (!std::isnan(st_.current[m]) && st_.current[m] > 0.9f * mc.trip_a)
      ilim_[m] = std::max(0.1f, ilim_[m] - 5.f * dt);
    else if (std::isnan(st_.current[m]) || st_.current[m] < 0.75f * mc.trip_a)
      ilim_[m] = std::min(1.f, ilim_[m] + 1.f * dt);
    cap *= ilim_[m];
    // Hold band. At rest the min_duty kick overshoots a tiny deadzone both ways
    // and the motor buzzes back and forth across its target. Once an idle motor
    // is inside its band, stop kicking: the gripper leadscrew can't be
    // back-driven so it parks with the motor off; arm motors keep a gentle
    // linear hold (P plus the frozen integral, no min_duty) for gravity. A real
    // disturbance (3x the band) brings back the full loop.
    bool idle = !free_travel && !traj_active_;
    if (m == 3 || m == 4)
      idle = idle && jvel_[kPitch] == 0 && jvel_[kRoll] == 0;
    else
      idle = idle && jvel_[m] == 0;
    const float unit_band = m == kGripper ? 0.3f : 0.15f;  // mm / degrees
    const float band = Clamp(unit_band * cfg_.joint[j].counts_per_unit, 4.f, 50.f);
    if (!idle)
      settled_[m] = false;
    else
      settled_[m] = std::fabs(e) < (settled_[m] ? 3.f * band : band);
    float out = 0;
    if (settled_[m]) {
      if (m == kGripper) {
        integ_[m] = 0;
      } else {
        const float hold = mc.kp * e + mc.ki * integ_[m];  // integrator frozen inside the band
        out = Clamp(hold, -cap, cap);
      }
    } else if (std::fabs(e) > 2.f || std::fabs(u) > 0.05f) {
      out = Sign(u) * std::min(cap, mc.min_duty + (1.f - mc.min_duty) * std::fabs(u));
    }
    st_.duty[m] = out;
    hal_.setMotor(m, out * mc.motor_dir);

    // Following error (homing/calibration use the stall detector instead). A
    // motor lagging at full drive slows the whole move down (feed_), so being
    // behind is not a fault by itself. Fault only when the motor is behind and not moving at all
    // (jam, or the encoder stopped counting), or far behind (runaway: encoder or
    // direction wrong).
    const float limit = cfg_.joint[j].follow_err * cfg_.joint[j].counts_per_unit;
    if (!free_travel) {
      const float ratio = std::fabs(e) / std::max(limit, 1.f);
      // Only a motor already at full drive (its duty cap, which includes the
      // current limit) slows the move: it can't go any faster. Below the cap
      // the error is what makes the drive (P loop), so a motor that is behind
      // just needs more of it; capping the error there capped the drive too,
      // and a motor with static friction or coarse counts/degree crawled or
      // never broke away at all.
      const bool full = std::fabs(out) >= 0.95f * cap;
      if (full) worst = std::max(worst, ratio);
      // Not moving: under 0.3 deg/s, or under 1 deg/s while pushing as hard as
      // it can (a hand holding the arm gives a little; a motor at full drive
      // that is merely slow still makes many deg/s).
      const bool still = std::fabs(mvel_[m]) < (full ? 1.f : 0.3f) * cfg_.joint[j].counts_per_unit;
      // Behind and not moving: use the current to tell what's wrong. Pushing
      // hard against something draws current (jam); driving with no current and
      // no counts means the encoder stopped (or the motor isn't connected). A
      // heavy move that draws a lot of current but still moves is fine.
      const bool stuck = ratio > 0.5f && still;
      // The gripper closing on an object stops against it: that's a grasp, not
      // a jam. Hold it where it stopped (the leadscrew keeps the grip). Only at
      // full drive: at the start of a move the leadscrew sits still while the
      // drive builds up to break its static friction, and that's not a grasp.
      if (m == kGripper && ratio <= 3.f) {
        grasp_ms_ = (stuck && full) ? grasp_ms_ + dt * 1000.f : 0.f;
        if (grasp_ms_ > 300.f) {
          const float c = jointCounts(kGripper);
          jtarget_[kGripper] = traj_from_[kGripper] = traj_to_[kGripper] = c;
          jvel_[kGripper] = 0;
          grasp_ms_ = 0;
        }
        fe_ms_[m] = 0;
        continue;
      }
      const bool have_i = !std::isnan(st_.current[m]);
      const bool high_i = have_i && st_.current[m] > 0.5f * mc.trip_a;
      const bool driven = std::fabs(out) > 0.4f;
      // The condition sets how long to wait and what to call it when it trips.
      const char* why = nullptr;
      float after_ms = 0;
      if (ratio > 3.f) {
        why = "following error on motor %d (encoder or direction wrong?)";
        after_ms = 200.f;
      } else if (stuck && high_i) {
        why = "motor %d jammed: not moving at high current";
        after_ms = 400.f;
      } else if (stuck && have_i && driven) {
        why = "motor %d not moving while driven, low current (encoder or wiring?)";
        after_ms = 750.f;
      } else if (stuck && !have_i) {
        why = "following error on motor %d: not moving (jam or encoder?)";
        after_ms = 750.f;
      }
      // One timer for all of them, leaky: it counts up while something is
      // wrong and down as fast otherwise. A hold that gives a little now and
      // then (a hand) still adds up, where a reset on every moving sample never
      // let it trip (each give reads as moving for ~50 ms through the velocity
      // filter); a motor stuck less than half the time drains away. Switching
      // between conditions keeps the time.
      fe_ms_[m] = why ? fe_ms_[m] + dt * 1000.f : std::max(0.f, fe_ms_[m] - dt * 1000.f);
      if (why && fe_ms_[m] > after_ms) {
        char buf[80];
        std::snprintf(buf, sizeof(buf), why, m + 1);
        fault(buf);
        return;
      }
    } else {
      fe_ms_[m] = 0;
    }
  }
  // Full speed while every motor at full drive is within 30% of its following
  // limit, easing to a stop at 80%; the lagging motor catches up and the move
  // carries on.
  feed_ = free_travel ? 1.f : Clamp((0.8f - worst) / 0.5f, 0.f, 1.f);
}

void Robot::softRange(int j, float shoulder_u, float& lo, float& hi) const {
  const JointConfig& jc = cfg_.joint[j];
  lo = std::min(jc.soft_min, jc.soft_max) + zero_shift_[j];
  hi = std::max(jc.soft_min, jc.soft_max) + zero_shift_[j];
  if (j == kElbow && cfg_.elbow_couple != 0.f && st_.homed[kShoulder]) {
    const float off = cfg_.elbow_couple * (shoulder_u - zero_shift_[kShoulder] - cfg_.elbow_ref);
    lo += off;
    hi += off;
  }
}

bool Robot::slewTo(int k, float goal, float speed, float dt) {
  const float d = goal - jtarget_[k];
  if (std::fabs(d) <= speed * dt * 1.5f) {
    jtarget_[k] = goal;
    jvel_[k] = 0;
    return true;
  }
  jvel_[k] = Sign(d) * speed;
  return false;
}

// Joint is pushing but not moving: hard stop, jam or (homing) missing switch.
bool Robot::blocked(int j, float dt) {
  float jvel[kJoints];
  motorsToJoints(mvel_, jvel);
  const float cpu = cfg_.joint[j].counts_per_unit;
  const float err = std::fabs(jtarget_[j] - jointCounts(j)) / cpu;
  const float vel = std::fabs(jvel[j]) / cpu;
  if (err > 1.5f && vel < 0.3f * cfg_.joint[j].home_speed)
    stall_ms_[j] += dt * 1000.f;
  else
    stall_ms_[j] = 0;
  return stall_ms_[j] >= cfg_.joint[j].stall_ms;
}

void Robot::holdHere() {
  float jc[kJoints];
  motorsToJoints(mpos_, jc);
  for (int j = 0; j < kJoints; ++j) {
    jtarget_[j] = jc[j];
    jvel_[j] = 0;
  }
  traj_active_ = false;
  limp_ = 0;
  for (int m = 0; m < kMotors; ++m) integ_[m] = 0;
}

bool Robot::setLimp(uint8_t mask) {
  if (!canMove()) return false;
  mask &= 0x1F;  // not the gripper: its leadscrew can't be moved by hand
  if (mask & 0x18) mask |= 0x18;
  if (traj_active_ || st_.mode == Mode::kJog) {  // a move or jog in progress stops where it is
    holdHere();
    st_.mode = Mode::kIdle;
  }
  limp_ = mask;
  for (int j = 0; j < kJoints; ++j)
    if (limp_ >> j & 1) jvel_[j] = 0;
  st_.limp = limp_;
  return true;
}

void Robot::fault(const char* why) {
  ++st_.stops;
  hal_.enableDrivers(false);
  st_.enabled = false;
  open_loop_ = false;
  traj_active_ = false;
  phase_ = Phase::kNone;
  queue_len_ = 0;
  st_.busy_joint = -1;
  st_.mode = Mode::kFault;
  std::snprintf(st_.fault, sizeof(st_.fault), "%s", why);
  for (int j = 0; j < kJoints; ++j) jvel_[j] = 0;
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------
bool Robot::enable() {
  // Enabling also clears a fault or E-stop latch (no separate Clear step);
  // after an E-stop, motor power must be back first.
  if ((st_.mode == Mode::kFault || st_.mode == Mode::kEStop) && !resetFault()) return false;
  if (!hal_.motorPowerOk()) {
    std::snprintf(err_, sizeof(err_), "no motor power (E-stop open?)");
    return false;
  }
  holdHere();
  vm_low_ms_ = nfault_ms_ = since_enable_ms_ = 0;
  for (int m = 0; m < kMotors; ++m) oc_ms_[m] = 0;
  st_.enabled = true;
  hal_.enableDrivers(true);
  if (st_.mode == Mode::kDisabled) st_.mode = Mode::kIdle;
  return true;
}

void Robot::configEdited(const RobotConfig& before) {
  if (!st_.enabled) return;
  bool moves = before.pitch_sign != cfg_.pitch_sign || before.roll_sign != cfg_.roll_sign ||
               before.elbow_couple != cfg_.elbow_couple || before.elbow_ref != cfg_.elbow_ref;
  for (int m = 0; m < kMotors; ++m)
    moves |= before.motor[m].motor_dir != cfg_.motor[m].motor_dir || before.motor[m].enc_dir != cfg_.motor[m].enc_dir;
  for (int j = 0; j < kJoints; ++j) {
    const JointConfig &a = before.joint[j], &b = cfg_.joint[j];
    moves |= a.counts_per_unit != b.counts_per_unit || a.home_pos != b.home_pos || a.soft_min != b.soft_min ||
             a.soft_max != b.soft_max || a.continuous != b.continuous;
  }
  if (moves) disable();
}

void Robot::disable() {
  if (st_.enabled) ++st_.stops;
  hal_.enableDrivers(false);
  st_.enabled = false;
  open_loop_ = false;
  traj_active_ = false;
  phase_ = Phase::kNone;
  queue_len_ = 0;
  st_.busy_joint = -1;
  st_.phase[0] = 0;
  for (int j = 0; j < kJoints; ++j) jvel_[j] = 0;
  limp_ = 0;
  st_.limp = 0;
  if (st_.mode != Mode::kFault && st_.mode != Mode::kEStop) st_.mode = Mode::kDisabled;
}

void Robot::stop() {
  if (!st_.enabled) return;
  ++st_.stops;
  open_loop_ = false;
  phase_ = Phase::kNone;
  queue_len_ = 0;
  st_.busy_joint = -1;
  st_.phase[0] = 0;
  holdHere();
  st_.mode = Mode::kIdle;
}

bool Robot::resetFault() {
  if (!hal_.motorPowerOk()) {
    std::snprintf(err_, sizeof(err_), "motor power still off (E-stop open?)");
    return false;
  }
  if (st_.mode == Mode::kFault || st_.mode == Mode::kEStop) st_.mode = Mode::kDisabled;
  st_.fault[0] = 0;
  return true;
}

bool Robot::canMove() {
  if (!st_.enabled) {
    std::snprintf(err_, sizeof(err_), "not enabled");
    return false;
  }
  if (st_.mode == Mode::kHoming || st_.mode == Mode::kCalibrating || st_.mode == Mode::kTest) {
    std::snprintf(err_, sizeof(err_), "busy (%s)", ModeName(st_.mode));
    return false;
  }
  return true;
}

bool Robot::jog(int j, float speed) {
  if (j < 0 || j >= kJoints || !canMove()) return false;
  if (st_.mode == Mode::kMoving) {
    holdHere();
  }
  speed = Clamp(speed, -1.f, 1.f);
  limp_ &= static_cast<uint8_t>(~((j == kPitch || j == kRoll) ? 0x18 : (1 << j)));
  jvel_[j] = speed * cfg_.joint[j].vmax * cfg_.joint[j].counts_per_unit;
  jog_deadline_[j] = hal_.millis() + cfg_.jog_timeout_ms;
  if (speed != 0) st_.mode = Mode::kJog;
  return true;
}

bool Robot::moveTo(const float* target, const bool* use, float speed) {
  if (!canMove()) return false;
  speed = Clamp(speed, 0.05f, 1.f);
  float T = 0.05f;
  for (int j = 0; j < kJoints; ++j) {
    traj_from_[j] = jtarget_[j];
    jvel_[j] = 0;
    traj_to_[j] = jtarget_[j];
    if (!use[j]) continue;
    limp_ &= static_cast<uint8_t>(~((j == kPitch || j == kRoll) ? 0x18 : (1 << j)));
    const JointConfig& jc = cfg_.joint[j];
    float u = target[j];
    if (st_.homed[j] && !jc.continuous) {
      float lo, hi;  // shoulder comes first, so traj_to_ already holds where it ends up
      softRange(j, countsToUnit(kShoulder, traj_to_[kShoulder]), lo, hi);
      u = Clamp(u, lo, hi);
    }
    traj_to_[j] = unitToCounts(j, u);
    float d = std::fabs(traj_to_[j] - traj_from_[j]) / jc.counts_per_unit;  // units
    float v = jc.vmax * speed, a = jc.amax * speed;
    float t1 = d / ((1.f - kAccelFrac) * v);
    float t2 = std::sqrt(d / ((1.f - kAccelFrac) * kAccelFrac * a));
    T = std::max(T, std::max(t1, t2));
  }
  traj_t_ = 0;
  traj_T_ = T;
  traj_active_ = true;
  st_.mode = Mode::kMoving;
  return true;
}

void Robot::setPhase(Phase p, const char* name) {
  phase_ = p;
  phase_t_ = 0;
  std::snprintf(st_.phase, sizeof(st_.phase), "%s", name);
}

bool Robot::home(int joint) {
  if (!canMove()) return false;
  queue_len_ = queue_pos_ = 0;
  // A continuous joint (roll) without a switch has nothing to home against:
  // its zero is set by hand (Calibrate > Hand calibration).
  auto homeable = [&](int j) { return cfg_.joint[j].has_switch || !cfg_.joint[j].continuous; };
  if (joint < 0) {
    for (int k = 0; k < kJoints; ++k)
      if (homeable(cfg_.home_order[k])) queue_[queue_len_++] = cfg_.home_order[k];
  } else if (joint < kJoints) {
    if (!homeable(joint)) {
      std::snprintf(err_, sizeof(err_), "no home switch: set its zero with hand calibration");
      return false;
    }
    queue_[queue_len_++] = joint;
  } else {
    return false;
  }
  job_is_calib_ = false;
  st_.mode = Mode::kHoming;
  holdHere();
  nextQueued();
  return true;
}

bool Robot::calibrate(int joint) {
  if (!canMove()) return false;
  queue_len_ = queue_pos_ = 0;
  for (int k = 0; k < kJoints; ++k) {
    int j = cfg_.home_order[k];
    if (joint >= 0 && j != joint) continue;
    if (cfg_.joint[j].continuous) {
      calib_[j] = CalibResult();
      calib_[j].result = Result::kSkipped;
      std::snprintf(calib_[j].note, sizeof(calib_[j].note), "no hard stops: use the 360 deg method");
      continue;
    }
    calib_[j] = CalibResult();
    queue_[queue_len_++] = j;
  }
  if (queue_len_ == 0) {
    std::snprintf(err_, sizeof(err_), "nothing to calibrate");
    return false;
  }
  job_is_calib_ = true;
  st_.mode = Mode::kCalibrating;
  holdHere();
  nextQueued();
  return true;
}

void Robot::nextQueued() {
  if (queue_pos_ >= queue_len_) {
    queue_len_ = 0;
    st_.busy_joint = -1;
    phase_ = Phase::kNone;
    st_.phase[0] = 0;
    if (st_.mode == Mode::kTest) {
      // A motor that turned against its encoder would run away once held.
      for (int k = 0; k < queue_pos_; ++k) {
        const MotorTestResult& r = mtest_[queue_[k]];
        if (r.delta_fwd < 0 && r.delta_rev > 0) {
          disable();
          break;
        }
      }
    }
    holdHere();
    open_loop_ = false;
    test_motor_ = -1;
    st_.mode = st_.enabled ? Mode::kIdle : Mode::kDisabled;
    return;
  }
  int item = queue_[queue_pos_++];
  if (st_.mode == Mode::kTest) {
    test_motor_ = item;
    mtest_[item] = MotorTestResult();
    st_.busy_joint = item;
    test_start_ = st_.counts[item];
    for (int m = 0; m < kMotors; ++m) open_duty_[m] = 0;
    open_loop_ = true;
    setPhase(Phase::kTestFwd, "forward pulse");
    return;
  }
  startJoint(item);
}

void Robot::startJoint(int j) {
  job_joint_ = j;
  st_.busy_joint = j;
  stall_ms_[j] = 0;
  holdHere();
  const JointConfig& jc = cfg_.joint[j];
  if (job_is_calib_ && st_.homed[j]) {
    setPhase(Phase::kCalToMin, "to min stop");
    return;
  }
  if (!jc.has_switch) {
    setPhase(Phase::kHomeGripClose, "closing to stop");
    return;
  }
  // Already on the switch: creep straight to its edge. (Backing off first can
  // drive into a hard stop: the ER-4u shoulder switch stays pressed right up
  // to its stop.)
  if (j < kSwitches && st_.sw[j])
    setPhase(Phase::kHomePass, "finding switch edge");
  else
    setPhase(Phase::kHomeSeek, "seeking switch");
  latch_ = 0;  // used as "already reversed" flag during seek
  seek_start_ = jointCounts(j);
}

void Robot::finishJoint() {
  int j = job_joint_;
  jvel_[j] = 0;
  stall_ms_[j] = 0;
  holdHere();
  nextQueued();
}

void Robot::runJob(float dt) {
  if (phase_ == Phase::kNone) return;
  phase_t_ += dt;
  const int j = job_joint_;

  // ---- motor test (open loop) ----
  if (st_.mode == Mode::kTest) {
    const int m = test_motor_;
    MotorTestResult& r = mtest_[m];
    const float tl = cfg_.test_ms / 1000.f;
    if (!std::isnan(st_.current[m])) r.peak_current = std::isnan(r.peak_current) ? st_.current[m] : std::max(r.peak_current, st_.current[m]);
    switch (phase_) {
      case Phase::kTestFwd:
        open_duty_[m] = cfg_.test_duty;
        if (phase_t_ >= tl) {
          r.delta_fwd = st_.counts[m] - test_start_;
          open_duty_[m] = 0;
          setPhase(Phase::kTestPause, "pause");
        }
        break;
      case Phase::kTestPause:
        if (phase_t_ >= 0.25f) {
          test_start_ = st_.counts[m];
          setPhase(Phase::kTestRev, "reverse pulse");
        }
        break;
      case Phase::kTestRev:
        open_duty_[m] = -cfg_.test_duty;
        if (phase_t_ >= tl) {
          r.delta_rev = st_.counts[m] - test_start_;
          open_duty_[m] = 0;
          setPhase(Phase::kTestDone, "settle");
        }
        break;
      case Phase::kTestDone:
        if (phase_t_ >= 0.25f) {
          const int thr = 15;
          const bool f = std::abs(r.delta_fwd) >= thr, b = std::abs(r.delta_rev) >= thr;
          const bool lowI = !std::isnan(r.peak_current) && r.peak_current < 0.05f;
          if (!f && !b) {
            r.result = Result::kFail;
            std::snprintf(r.note, sizeof(r.note), "%s",
                          lowI ? "no current: check motor wiring / driver" : "no encoder counts: jammed, or encoder fault");
          } else if (r.delta_fwd > 0 && r.delta_rev < 0 && f && b) {
            r.result = Result::kPass;
            std::snprintf(r.note, sizeof(r.note), "direction and encoder OK");
          } else if (r.delta_fwd < 0 && r.delta_rev > 0 && f && b) {
            r.result = Result::kWarn;
            std::snprintf(r.note, sizeof(r.note), "motor and encoder disagree: tap Flip motor");
          } else {
            r.result = Result::kWarn;
            std::snprintf(r.note, sizeof(r.note), "moved one way only: at a stop, or weak encoder channel");
          }
          nextQueued();
        }
        break;
      default:
        break;
    }
    return;
  }

  const JointConfig& jc = cfg_.joint[j];
  const float cpu = jc.counts_per_unit;
  const float seek = jc.home_speed * cpu;  // counts/s
  const bool on = j < kSwitches ? st_.sw[j] : false;

  switch (phase_) {
    case Phase::kHomeSeek: {
      jvel_[j] = (latch_ != 0 ? -jc.home_dir : jc.home_dir) * seek;
      // Continuous joints (roll) have no stops: give up on a direction after 1.5 turns (counts/deg may still be an estimate).
      const bool too_far = jc.continuous && std::fabs(jointCounts(j) - seek_start_) > 540.f * cpu;
      if (on) {
        holdHere();  // start the creep from here, not from a target that ran ahead
        setPhase(Phase::kHomePass, "finding switch edge");
      } else if (blocked(j, dt) || too_far) {
        if (latch_ == 0) {  // hit a stop without seeing the switch: search the other way once
          latch_ = 1;
          stall_ms_[j] = 0;
          holdHere();
          seek_start_ = jointCounts(j);
        } else {
          char buf[64];
          std::snprintf(buf, sizeof(buf), "homing %s: switch not found", jc.name);
          fault(buf);
        }
      }
      break;
    }
    case Phase::kHomePass: {
      // Always creep in home_dir, even if the search found the switch while
      // moving the other way (after reversing at a stop): the edge is then
      // the same one, reached from the same side, every time. Creeping on in
      // the reversed direction can run into a stop with the switch still
      // pressed, as on the ER-4u shoulder.
      jvel_[j] = jc.home_dir * seek * 0.3f;
      if (!on) {
        // home_dir-side edge of the switch, approached the same way every time.
        zero_[j] = jointCounts(j);
        zero_shift_[j] = 0;
        st_.homed[j] = true;
        if (job_is_calib_) calib_[j].home_counts = static_cast<int32_t>(zero_[j]);
        jvel_[j] = 0;
        holdHere();
        setPhase(Phase::kHomeSettle, "settling");
      } else if (blocked(j, dt)) {
        fault("homing: stuck on the switch");
      }
      break;
    }
    case Phase::kHomeSettle:
      if (phase_t_ > 0.3f) {
        if (job_is_calib_)
          setPhase(Phase::kCalToMin, "to min stop");
        else
          finishJoint();
      }
      break;
    case Phase::kHomeGripClose:
      jvel_[j] = -seek;
      if (blocked(j, dt)) {
        jvel_[j] = 0;
        zero_[j] = jointCounts(j) - jc.home_pos * cpu;  // closed = 0 mm
        zero_shift_[j] = 0;
        st_.homed[j] = true;
        if (job_is_calib_) {
          calib_[j].home_counts = static_cast<int32_t>(zero_[j]);
          holdHere();
          setPhase(Phase::kCalToMin, "to min stop");
        } else {
          holdHere();
          setPhase(Phase::kHomeGripOpen, "opening");
        }
      }
      break;
    case Phase::kHomeGripOpen: {
      const float goal = unitToCounts(j, cfg_.gripper_open_mm);
      jvel_[j] = seek;
      if (jtarget_[j] >= goal) {
        jtarget_[j] = goal;
        finishJoint();
      }
      break;
    }
    case Phase::kCalToMin:
      jvel_[j] = -seek;
      if (blocked(j, dt)) {
        calib_[j].min_counts = static_cast<int32_t>(jointCounts(j));
        stall_ms_[j] = 0;
        holdHere();
        setPhase(Phase::kCalToMax, "to max stop");
      }
      break;
    case Phase::kCalToMax:
      if (phase_t_ < 0.3f) break;  // let it relax off the stop
      jvel_[j] = seek;
      if (blocked(j, dt)) {
        CalibResult& r = calib_[j];
        r.max_counts = static_cast<int32_t>(jointCounts(j));
        const float span = static_cast<float>(r.max_counts - r.min_counts);
        const float range = jc.spec_max - jc.spec_min;
        if (span < 50.f) {
          r.result = Result::kFail;
          std::snprintf(r.note, sizeof(r.note), "span only %.0f counts", span);
        } else {
          r.counts_per_unit = span / range;
          r.home_pos = jc.spec_min + (zero_[j] - r.min_counts) / r.counts_per_unit;
          const float margin = j == kGripper ? 1.f : 3.f;
          r.soft_min = jc.spec_min + margin;
          r.soft_max = jc.spec_max - margin;
          const float ratio = r.counts_per_unit / jc.counts_per_unit;
          r.result = (ratio > 0.5f && ratio < 2.f) || !jc.cpu_calibrated ? Result::kPass : Result::kWarn;
          std::snprintf(r.note, sizeof(r.note), "%.1f counts/%s over %.0f %s", r.counts_per_unit,
                        j == kGripper ? "mm" : "deg", range, j == kGripper ? "mm" : "deg");
          if (j == kElbow && st_.homed[kShoulder]) {
            r.has_ref = true;
            r.ref_rel = jtarget_[kShoulder] - zero_[kShoulder];
          }
        }
        stall_ms_[j] = 0;
        holdHere();
        if (j == kElbow && r.has_ref) {
          couple_stop_ = jointCounts(j);
          setPhase(Phase::kCalCoupleBack, "backing off");
        } else {
          setPhase(Phase::kCalReturn, "returning home");
        }
      }
      break;
    // Elbow only: tilt the shoulder 20 deg and find the max stop again, to see
    // how far the stop moves with the shoulder (belt-driven forearm).
    case Phase::kCalCoupleBack:
      if (slewTo(j, couple_stop_ - 30.f * calib_[j].counts_per_unit, seek * 2.f, dt)) {
        const JointConfig& sc = cfg_.joint[kShoulder];
        couple_s0_ = jtarget_[kShoulder];
        const float s0 = countsToUnit(kShoulder, couple_s0_);
        couple_ds_ = (s0 + 21.f < std::max(sc.soft_min, sc.soft_max) + zero_shift_[kShoulder]) ? 20.f : -20.f;
        setPhase(Phase::kCalCoupleShoulder, "tilting shoulder");
      }
      break;
    case Phase::kCalCoupleShoulder: {
      const JointConfig& sc = cfg_.joint[kShoulder];
      const float sgoal = couple_s0_ + couple_ds_ * sc.counts_per_unit;
      if (slewTo(kShoulder, sgoal, sc.home_speed * sc.counts_per_unit, dt) && std::fabs(sgoal - jointCounts(kShoulder)) < sc.counts_per_unit) {
        stall_ms_[j] = 0;
        setPhase(Phase::kCalCoupleSeek, "to max stop again");
      } else if (phase_t_ > 15.f) {
        setPhase(Phase::kCalCoupleUndo, "returning shoulder");  // couldn't get there: skip the check
      }
      break;
    }
    case Phase::kCalCoupleSeek:
      if (phase_t_ < 0.3f) break;
      jvel_[j] = seek;
      if (blocked(j, dt)) {
        CalibResult& r = calib_[j];
        const float moved = jointCounts(j) - couple_stop_;  // elbow counts
        const float ds = jointCounts(kShoulder) - couple_s0_;  // shoulder counts
        if (std::fabs(ds) > 1.f) {
          float k = moved / ds;
          const float k_units = k * cfg_.joint[kShoulder].counts_per_unit / r.counts_per_unit;
          if (std::fabs(k_units) < 0.2f) k = 0;  // stop doesn't really move
          r.couple_c = Clamp(k, -2.f * r.counts_per_unit / cfg_.joint[kShoulder].counts_per_unit,
                             2.f * r.counts_per_unit / cfg_.joint[kShoulder].counts_per_unit);
          r.has_couple = true;
          const size_t n = std::strlen(r.note);
          std::snprintf(r.note + n, sizeof(r.note) - n, ", stop moves %.2fx shoulder", k_units);
        }
        stall_ms_[j] = 0;
        holdHere();
        couple_stop_ = jointCounts(j);
        setPhase(Phase::kCalCoupleOff, "backing off");
      }
      break;
    case Phase::kCalCoupleOff:
      if (slewTo(j, couple_stop_ - 30.f * calib_[j].counts_per_unit, seek * 2.f, dt))
        setPhase(Phase::kCalCoupleUndo, "returning shoulder");
      break;
    case Phase::kCalCoupleUndo: {
      const JointConfig& sc = cfg_.joint[kShoulder];
      jvel_[j] = 0;
      if (slewTo(kShoulder, couple_s0_, sc.home_speed * sc.counts_per_unit, dt) && std::fabs(couple_s0_ - jointCounts(kShoulder)) < sc.counts_per_unit)
        setPhase(Phase::kCalReturn, "returning home");
      else if (phase_t_ > 15.f)
        setPhase(Phase::kCalReturn, "returning home");
      break;
    }
    case Phase::kCalReturn: {
      const float goal = zero_[j];
      const float d = goal - jtarget_[j];
      if (std::fabs(d) <= seek * dt * 2.f) {
        jtarget_[j] = goal;
        jvel_[j] = 0;
        if (phase_t_ > 0.2f && std::fabs(goal - jointCounts(j)) < 2.f * cpu) finishJoint();
      } else {
        jvel_[j] = Sign(d) * seek * 2.f;
        phase_t_ = 0;
      }
      if (phase_t_ > 5.f) finishJoint();
      break;
    }
    default:
      break;
  }
}

bool Robot::testMotor(int motor) {
  if (motor < 0 || motor >= kMotors) return false;
  if (!canMove()) return false;
  holdHere();
  queue_len_ = queue_pos_ = 0;
  queue_[queue_len_++] = motor;
  test_kind_ = TestKind::kMotor;
  st_.mode = Mode::kTest;
  nextQueued();
  return true;
}

bool Robot::selfTest() {
  if (!canMove()) return false;
  holdHere();
  queue_len_ = queue_pos_ = 0;
  for (int m = 0; m < kMotors; ++m) {
    queue_[queue_len_++] = m;
    mtest_[m] = MotorTestResult();
  }
  test_kind_ = TestKind::kSelfTest;
  st_.mode = Mode::kTest;
  nextQueued();
  return true;
}

// ---------------------------------------------------------------------------
// Hand calibration: motors off, the user moves one joint by hand from one end
// of its travel to the other (through the home switch), marking each end.
// Same result as calibrate() without driving into the stops, and it leaves
// the joint homed.
// ---------------------------------------------------------------------------
bool Robot::handBegin(int j) {
  if (j < 0 || j >= kJoints) return false;
  // The gripper's leadscrew can't be turned by hand: it is jogged to each end
  // with the motors on. Every other joint is moved by hand, motors off.
  if (st_.enabled && j != kGripper) {
    std::snprintf(err_, sizeof(err_), "disable the motors first");
    return false;
  }
  if (j == kGripper) st_.homed[j] = false;  // so the old soft limits don't stop the jog short of the ends
  hand_j_ = j;
  hand_has_[0] = hand_has_[1] = false;
  hand_sw_seen_ = false;
  calib_[j] = CalibResult();
  return true;
}

bool Robot::handMark(int j, int end) {
  if (j < 0 || j != hand_j_ || end < 0 || end > 1) {
    std::snprintf(err_, sizeof(err_), "start hand calibration of that joint first");
    return false;
  }
  hand_mark_[end] = jointCounts(j);
  hand_has_[end] = true;
  return true;
}

bool Robot::handFinish(int j) {
  if (j < 0 || j != hand_j_ || !hand_has_[0] || !hand_has_[1]) {
    std::snprintf(err_, sizeof(err_), "mark both ends first");
    return false;
  }
  const JointConfig& jc = cfg_.joint[j];
  CalibResult& r = calib_[j];
  r = CalibResult();
  const float lo = std::min(hand_mark_[0], hand_mark_[1]), hi = std::max(hand_mark_[0], hand_mark_[1]);
  r.min_counts = static_cast<int32_t>(lo);
  r.max_counts = static_cast<int32_t>(hi);
  const float span = hi - lo;
  // Roll needs no switch: its first mark ("flat") is 0 degrees.
  const bool sw = j < kSwitches && jc.has_switch && !jc.continuous;
  const char* unit = j == kGripper ? "mm" : "deg";
  if (span < 50.f)
    std::snprintf(r.note, sizeof(r.note), "span only %.0f counts: move it end to end", span);
  else if (sw && !hand_sw_seen_)
    std::snprintf(r.note, sizeof(r.note), "home switch never pressed: move through it");
  if (r.note[0]) {
    r.result = Result::kFail;
    std::snprintf(err_, sizeof(err_), "%s", r.note);
    return false;
  }
  // The zero is the switch edge homing finds: the home_dir side of the pressed region.
  const float edge = jc.home_dir > 0 ? hand_sw_hi_ : hand_sw_lo_;
  float zero;
  if (jc.continuous) {  // mark 0 is "flat" (0 deg); mark 1 is one full turn from it
    r.counts_per_unit = span / 360.f;
    r.home_pos = jc.home_pos;
    r.soft_min = jc.soft_min;
    r.soft_max = jc.soft_max;
    zero = hand_mark_[0] + jc.home_pos * r.counts_per_unit;  // reads 0 at the flat mark
    // Zeroed by hand from now on: Home All leaves it alone instead of
    // hunting for a switch it may not have.
    cfg_.joint[j].has_switch = false;
  } else {
    r.counts_per_unit = span / (jc.spec_max - jc.spec_min);
    const float margin = j == kGripper ? 1.f : 3.f;
    r.soft_min = jc.spec_min + margin;
    r.soft_max = jc.spec_max - margin;
    if (sw) {
      zero = edge;
      r.home_pos = jc.spec_min + (edge - lo) / r.counts_per_unit;
    } else {  // gripper: the closed end reads spec_min
      r.home_pos = jc.home_pos;
      zero = lo + (jc.home_pos - jc.spec_min) * r.counts_per_unit;
    }
  }
  r.home_counts = static_cast<int32_t>(zero);
  r.result = Result::kPass;
  if (jc.continuous)
    std::snprintf(r.note, sizeof(r.note), "%.1f counts/%s, flat = 0 %s", r.counts_per_unit, unit, unit);
  else if (sw)
    std::snprintf(r.note, sizeof(r.note), "%.1f counts/%s, switch at %.1f %s", r.counts_per_unit, unit, r.home_pos, unit);
  else
    std::snprintf(r.note, sizeof(r.note), "%.1f counts/%s", r.counts_per_unit, unit);
  applyCalibration(j);
  if (j == kElbow && st_.homed[kShoulder]) cfg_.elbow_ref = countsToUnit(kShoulder, jointCounts(kShoulder)) - zero_shift_[kShoulder];
  zero_[j] = zero;
  zero_shift_[j] = 0;
  st_.homed[j] = true;
  jtarget_[j] = jointCounts(j);
  hand_j_ = -1;
  return true;
}

bool Robot::applyCalibration(int j) {
  if (j < 0 || j >= kJoints || (calib_[j].result != Result::kPass && calib_[j].result != Result::kWarn)) {
    std::snprintf(err_, sizeof(err_), "no calibration result for that joint");
    return false;
  }
  JointConfig& jc = cfg_.joint[j];
  const CalibResult& r = calib_[j];
  jc.counts_per_unit = r.counts_per_unit;
  jc.cpu_calibrated = true;
  jc.home_pos = r.home_pos;
  jc.soft_min = r.soft_min;
  jc.soft_max = r.soft_max;
  if (j == kElbow && r.has_ref) {
    const JointConfig& sc = cfg_.joint[kShoulder];
    cfg_.elbow_ref = sc.home_pos + r.ref_rel / sc.counts_per_unit;
    if (r.has_couple) cfg_.elbow_couple = r.couple_c * sc.counts_per_unit / jc.counts_per_unit;
  }
  return true;
}

void Robot::flipMotorDir(int m) {
  if (m < 0 || m >= kMotors) return;
  if (st_.enabled) disable();  // the loop would drive it the wrong way from the next tick
  cfg_.motor[m].motor_dir = -cfg_.motor[m].motor_dir;
}

void Robot::invertJoint(int j) {
  if (j < 0 || j >= kJoints) return;
  if (j == kPitch || j == kRoll) {
    // The wrist motors and encoders are fine on their own (the motor test checks
    // them); only the differential math runs this axis the wrong way. Flip the
    // axis sign in the kinematics and leave both motors alone. home_dir, limits
    // and home_pos stay as they are: they describe the joint, which now reads the
    // right way, so homing also heads the right way.
    int8_t& sign = (j == kPitch) ? cfg_.pitch_sign : cfg_.roll_sign;
    sign = static_cast<int8_t>(-sign);
    // Same motor targets in the new sign: nothing moves.
    jtarget_[j] = -jtarget_[j];
    zero_[j] = -zero_[j];
    zero_shift_[j] = 0;
    traj_from_[j] = -traj_from_[j];
    traj_to_[j] = -traj_to_[j];
    jvel_[j] = 0;
    st_.homed[j] = false;
    return;
  }
  if (st_.enabled) disable();  // the position changes sign, the target would not
  if (j == kShoulder || j == kElbow) cfg_.elbow_couple = 0;  // re-run elbow calibration
  cfg_.motor[j].enc_dir = -cfg_.motor[j].enc_dir;
  cfg_.motor[j].motor_dir = -cfg_.motor[j].motor_dir;
  zero_shift_[j] = 0;
  // Same physical homing direction in the new joint sign.
  cfg_.joint[j].home_dir = -cfg_.joint[j].home_dir;
  st_.homed[j] = false;
}

void Robot::setZeroHere(int j) {
  if (j < 0 || j >= kJoints) return;
  const JointConfig& jc = cfg_.joint[j];
  // The soft limits mark physical stops found by calibration. Re-zeroing moves
  // the frame, so shift them with it or the range ends up lopsided (e.g. the
  // elbow stopping well short of its stop on one side). Only until the next
  // homing, which brings the calibrated frame back: the config keeps its limits.
  if (st_.homed[j] && !jc.continuous) zero_shift_[j] += jc.home_pos - countsToUnit(j, jointCounts(j));
  zero_[j] = jointCounts(j);
  jtarget_[j] = zero_[j];
  st_.homed[j] = true;
}

void Robot::setCountsPerUnit(int j, float cpu) {
  if (j < 0 || j >= kJoints || cpu <= 0) return;
  // keep the current position reading continuous
  const float pos = countsToUnit(j, jointCounts(j));
  cfg_.joint[j].counts_per_unit = cpu;
  cfg_.joint[j].cpu_calibrated = true;
  zero_[j] = jointCounts(j) - (pos - cfg_.joint[j].home_pos) * cpu;
}

void Robot::resetSwitchTest() {
  for (int s = 0; s < kSwitches; ++s) st_.sw_seen_on[s] = st_.sw_seen_off[s] = false;
}

void Robot::resetEncoderTest() {
  for (int m = 0; m < kMotors; ++m) st_.enc_min[m] = st_.enc_max[m] = st_.counts[m];
}

}  // namespace scorbot
