#include "api.h"

#include <cmath>
#include <cstdio>
#include <cstring>

using namespace scorbot;

namespace {

double R(float v, int digits) {  // rounded for compact JSON; NAN stays NAN -> null
  if (std::isnan(v)) return NAN;
  const double p = std::pow(10.0, digits);
  return std::round(v * p) / p;
}

template <typename T, typename F>
cJSON* Arr(const T* v, int n, F conv) {
  cJSON* a = cJSON_CreateArray();
  for (int i = 0; i < n; ++i) cJSON_AddItemToArray(a, conv(v[i]));
  return a;
}

cJSON* Num(double v) { return std::isnan(v) ? cJSON_CreateNull() : cJSON_CreateNumber(v); }

int IntField(const cJSON* msg, const char* k, int dflt) {
  const cJSON* n = cJSON_GetObjectItemCaseSensitive(msg, k);
  return cJSON_IsNumber(n) ? n->valueint : dflt;
}

double NumField(const cJSON* msg, const char* k, double dflt) {
  const cJSON* n = cJSON_GetObjectItemCaseSensitive(msg, k);
  return cJSON_IsNumber(n) ? n->valuedouble : dflt;
}

// mtest, cal and the static part of hw: the slow-changing state.
void AddInfo(cJSON* o, const InfoSnapshot& snap, const HwInfo& hw) {
  cJSON* tests = cJSON_AddArrayToObject(o, "mtest");
  for (int m = 0; m < kMotors; ++m) {
    const MotorTestResult& r = snap.mtest[m];
    cJSON* t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "r", ResultName(r.result));
    cJSON_AddNumberToObject(t, "fwd", r.delta_fwd);
    cJSON_AddNumberToObject(t, "rev", r.delta_rev);
    cJSON_AddItemToObject(t, "i", Num(R(r.peak_current, 2)));
    cJSON_AddStringToObject(t, "note", r.note);
    cJSON_AddItemToArray(tests, t);
  }
  cJSON* cals = cJSON_AddArrayToObject(o, "cal");
  for (int j = 0; j < kJoints; ++j) {
    const CalibResult& r = snap.cal[j];
    cJSON* c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "r", ResultName(r.result));
    cJSON_AddNumberToObject(c, "min", r.min_counts);
    cJSON_AddNumberToObject(c, "max", r.max_counts);
    cJSON_AddItemToObject(c, "cpu", Num(R(r.counts_per_unit, 2)));
    cJSON_AddItemToObject(c, "home", Num(R(r.home_pos, 2)));
    cJSON_AddItemToObject(c, "smin", Num(R(r.soft_min, 1)));
    cJSON_AddItemToObject(c, "smax", Num(R(r.soft_max, 1)));
    cJSON_AddStringToObject(c, "note", r.note);
    cJSON_AddItemToArray(cals, c);
  }

  cJSON* h = cJSON_AddObjectToObject(o, "hw");
  cJSON_AddBoolToObject(h, "expander", hw.expander);
  cJSON_AddBoolToObject(h, "adc0", hw.adc[0]);
  cJSON_AddBoolToObject(h, "adc1", hw.adc[1]);
  cJSON_AddStringToObject(h, "net", hw.net_mode);
  cJSON_AddStringToObject(h, "ip", hw.ip);
  cJSON_AddStringToObject(h, "ssid", hw.ssid);
  cJSON_AddStringToObject(h, "reset", hw.reset);  // rssi and uptime change often: they go in the live frame
}

}  // namespace

namespace api {

cJSON* State(const Robot& robot, const RobotConfig& cfg, const HwInfo& hw) {
  const Status& s = robot.status();
  cJSON* o = cJSON_CreateObject();
  cJSON_AddStringToObject(o, "t", "state");
  cJSON_AddStringToObject(o, "mode", ModeName(s.mode));
  cJSON_AddBoolToObject(o, "enabled", s.enabled);
  cJSON_AddStringToObject(o, "fault", s.fault);
  cJSON_AddStringToObject(o, "phase", s.phase);
  cJSON_AddNumberToObject(o, "busy", s.busy_joint);
  cJSON_AddBoolToObject(o, "vm_ok", s.vm_ok);
  cJSON_AddItemToObject(o, "vm", Num(R(s.vm, 2)));
  cJSON_AddBoolToObject(o, "drv_fault", s.driver_fault);
  cJSON_AddNumberToObject(o, "limp", s.limp);
  cJSON_AddNumberToObject(o, "stops", s.stops);

  cJSON_AddItemToObject(o, "pos", Arr(s.pos, kJoints, [](float v) { return Num(R(v, 2)); }));
  cJSON_AddItemToObject(o, "tgt", Arr(s.target, kJoints, [](float v) { return Num(R(v, 2)); }));
  cJSON_AddItemToObject(o, "homed", Arr(s.homed, kJoints, [](bool v) { return cJSON_CreateBool(v); }));
  cJSON_AddItemToObject(o, "counts", Arr(s.counts, kMotors, [](int32_t v) { return cJSON_CreateNumber(v); }));
  cJSON_AddItemToObject(o, "duty", Arr(s.duty, kMotors, [](float v) { return Num(R(v, 3)); }));
  cJSON_AddItemToObject(o, "cur", Arr(s.current, kMotors, [](float v) { return Num(R(v, 3)); }));
  cJSON_AddItemToObject(o, "sw", Arr(s.sw, kSwitches, [](bool v) { return cJSON_CreateBool(v); }));
  cJSON_AddItemToObject(o, "sw_on", Arr(s.sw_seen_on, kSwitches, [](bool v) { return cJSON_CreateBool(v); }));
  cJSON_AddItemToObject(o, "sw_off", Arr(s.sw_seen_off, kSwitches, [](bool v) { return cJSON_CreateBool(v); }));
  cJSON_AddItemToObject(o, "emin", Arr(s.enc_min, kMotors, [](int32_t v) { return cJSON_CreateNumber(v); }));
  cJSON_AddItemToObject(o, "emax", Arr(s.enc_max, kMotors, [](int32_t v) { return cJSON_CreateNumber(v); }));
  bool cal[kJoints];
  for (int j = 0; j < kJoints; ++j) cal[j] = cfg.joint[j].cpu_calibrated;
  cJSON_AddItemToObject(o, "calibrated", Arr(cal, kJoints, [](bool v) { return cJSON_CreateBool(v); }));

  InfoSnapshot snap;
  Snapshot(robot, &snap);
  AddInfo(o, snap, hw);
  cJSON_AddNumberToObject(cJSON_GetObjectItemCaseSensitive(o, "hw"), "rssi", hw.rssi);
  cJSON_AddNumberToObject(cJSON_GetObjectItemCaseSensitive(o, "hw"), "uptime", hw.uptime_s);
  return o;
}

void Snapshot(const Robot& robot, InfoSnapshot* out) {
  for (int m = 0; m < kMotors; ++m) out->mtest[m] = robot.motorTest(m);
  for (int j = 0; j < kJoints; ++j) out->cal[j] = robot.calibResult(j);
}

cJSON* Info(const InfoSnapshot& snap, const HwInfo& hw) {
  cJSON* o = cJSON_CreateObject();
  cJSON_AddStringToObject(o, "t", "info");
  AddInfo(o, snap, hw);
  return o;
}

void FillLive(const Robot& robot, const RobotConfig& cfg, const HwInfo& hw, wire::Live* out) {
  const Status& s = robot.status();
  wire::Live& w = *out;
  std::memset(&w, 0, sizeof(w));
  w.magic = wire::kMagic;
  w.version = wire::kVersion;
  w.mode = static_cast<uint8_t>(s.mode);
  // bits 3..7: joints 0..4 limp (teach mode)
  w.flags = static_cast<uint8_t>((s.enabled ? 1 : 0) | (s.vm_ok ? 2 : 0) | (s.driver_fault ? 4 : 0) | ((s.limp & 0x1F) << 3));
  w.busy = static_cast<int8_t>(s.busy_joint);
  for (int j = 0; j < kJoints; ++j) {
    w.homed |= s.homed[j] << j;
    w.calibrated |= cfg.joint[j].cpu_calibrated << j;
    w.pos[j] = s.pos[j];
    w.tgt[j] = s.target[j];
  }
  for (int i = 0; i < kSwitches; ++i) {
    w.sw |= s.sw[i] << i;
    w.sw_on |= s.sw_seen_on[i] << i;
    w.sw_off |= s.sw_seen_off[i] << i;
  }
  w.rssi = static_cast<int8_t>(hw.rssi < -128 ? -128 : (hw.rssi > 0 ? 0 : hw.rssi));
  w.vm = s.vm;
  for (int m = 0; m < kMotors; ++m) {
    w.duty[m] = s.duty[m];
    w.cur[m] = s.current[m];
    w.counts[m] = s.counts[m];
    w.emin[m] = s.enc_min[m];
    w.emax[m] = s.enc_max[m];
  }
  w.uptime_s = hw.uptime_s;
  std::snprintf(w.fault, sizeof(w.fault), "%s", s.fault);
  std::snprintf(w.phase, sizeof(w.phase), "%s", s.phase);
  w.stops = s.stops;
}


void Command(Robot& robot, RobotConfig& cfg, const cJSON* msg, cJSON* reply, bool* config_changed) {
  const cJSON* c = cJSON_GetObjectItemCaseSensitive(msg, "cmd");
  const char* cmd = cJSON_IsString(c) ? c->valuestring : "";
  bool ok = true;
  const char* err = nullptr;
  const int joint = IntField(msg, "joint", -1);
  const int motor = IntField(msg, "motor", -1);
  *config_changed = false;

  if (!std::strcmp(cmd, "enable")) {
    ok = robot.enable();
    cJSON_AddNumberToObject(reply, "stops", robot.status().stops);
  } else if (!std::strcmp(cmd, "disable")) {
    robot.disable();
  } else if (!std::strcmp(cmd, "stop")) {
    robot.stop();
  } else if (!std::strcmp(cmd, "reset")) {
    ok = robot.resetFault();
  } else if (!std::strcmp(cmd, "limp")) {
    ok = robot.setLimp(static_cast<uint8_t>(IntField(msg, "mask", 0)));
  } else if (!std::strcmp(cmd, "jog")) {
    ok = robot.jog(joint, static_cast<float>(NumField(msg, "speed", 0)));
  } else if (!std::strcmp(cmd, "move")) {
    const cJSON* pos = cJSON_GetObjectItemCaseSensitive(msg, "pos");
    float tgt[kJoints] = {};
    bool use[kJoints] = {};
    for (int j = 0; j < kJoints && cJSON_IsArray(pos); ++j) {
      const cJSON* v = cJSON_GetArrayItem(pos, j);
      if (cJSON_IsNumber(v)) {
        tgt[j] = static_cast<float>(v->valuedouble);
        use[j] = true;
      }
    }
    ok = robot.moveTo(tgt, use, static_cast<float>(NumField(msg, "speed", 0.5)));
    if (ok) {  // what will happen, so the UI can show it without streaming positions
      cJSON* t = cJSON_AddArrayToObject(reply, "target");
      for (int j = 0; j < kJoints; ++j) cJSON_AddItemToArray(t, Num(R(robot.moveTarget(j), 2)));
      cJSON_AddItemToObject(reply, "T", Num(R(robot.moveTime(), 3)));
    }
  } else if (!std::strcmp(cmd, "home")) {
    ok = robot.home(joint);
  } else if (!std::strcmp(cmd, "calibrate")) {
    ok = robot.calibrate(joint);
  } else if (!std::strcmp(cmd, "apply_calibration")) {
    if (joint < 0) {
      bool any = false;
      for (int j = 0; j < kJoints; ++j) any |= robot.applyCalibration(j);
      ok = any;
    } else {
      ok = robot.applyCalibration(joint);
    }
    *config_changed = ok;
  } else if (!std::strcmp(cmd, "hand_begin")) {
    ok = robot.handBegin(joint);
  } else if (!std::strcmp(cmd, "hand_mark")) {
    ok = robot.handMark(joint, IntField(msg, "end", -1));
  } else if (!std::strcmp(cmd, "hand_finish")) {
    ok = robot.handFinish(joint);
    *config_changed = ok;
    if (ok) {
      const CalibResult& r = robot.calibResult(joint);
      cJSON_AddStringToObject(reply, "note", r.note);
      cJSON_AddItemToObject(reply, "cpu", Num(R(r.counts_per_unit, 2)));
      cJSON_AddItemToObject(reply, "home", Num(R(r.home_pos, 2)));
      cJSON_AddItemToObject(reply, "smin", Num(R(r.soft_min, 1)));
      cJSON_AddItemToObject(reply, "smax", Num(R(r.soft_max, 1)));
    }
  } else if (!std::strcmp(cmd, "test_motor")) {
    ok = robot.testMotor(motor);
  } else if (!std::strcmp(cmd, "self_test")) {
    ok = robot.selfTest();
  } else if (!std::strcmp(cmd, "flip_motor")) {
    robot.flipMotorDir(motor);
    *config_changed = true;
  } else if (!std::strcmp(cmd, "invert_joint")) {
    robot.invertJoint(joint);
    *config_changed = true;
  } else if (!std::strcmp(cmd, "zero_here")) {
    robot.setZeroHere(joint);
  } else if (!std::strcmp(cmd, "set_cpu")) {
    const double v = NumField(msg, "value", 0);
    if (v > 0) {
      robot.setCountsPerUnit(joint, static_cast<float>(v));
      *config_changed = true;
    } else {
      ok = false;
      err = "value must be > 0";
    }
  } else if (!std::strcmp(cmd, "reset_switch_test")) {
    robot.resetSwitchTest();
  } else if (!std::strcmp(cmd, "reset_encoder_test")) {
    robot.resetEncoderTest();
  } else if (!std::strcmp(cmd, "defaults")) {
    robot.disable();
    cfg = DefaultConfig();
    *config_changed = true;
  } else {
    ok = false;
    err = "unknown command";
  }
  if (!ok && !err) err = robot.lastError();
  cJSON_AddBoolToObject(reply, "ok", ok);
  if (!ok) cJSON_AddStringToObject(reply, "error", err ? err : "failed");
}

}  // namespace api
