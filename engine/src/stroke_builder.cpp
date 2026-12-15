#include "ink/stroke_builder.h"

#include <algorithm>
#include <cmath>

#include "ink/spline.h"

namespace ink {

namespace {
constexpr size_t kAwaitWindow = 96;     // control points scanned for pending estimates
constexpr double kAwaitTimeout = 0.25;  // s; an estimate older than this is considered final
constexpr float kMinSnapSizeView = 12.0f;

float median(std::vector<float> v) {
  if (v.empty()) return 0.0f;
  size_t mid = v.size() / 2;
  std::nth_element(v.begin(), v.begin() + static_cast<long>(mid), v.end());
  return v[mid];
}
}  // namespace

StrokeBuilder::StrokeBuilder(const Brush& brush) : brush_(brush) {}

void StrokeBuilder::setBrush(const Brush& brush) {
  if (active_) {
    pendingBrush_ = brush;
    hasPendingBrush_ = true;
  } else {
    brush_ = brush;
  }
}

void StrokeBuilder::setViewScale(float viewPointsPerUnit) {
  if (viewPointsPerUnit > 1e-4f) viewScale_ = viewPointsPerUnit;
}

void StrokeBuilder::resetState() {
  raw_.clear();
  points_.clear();
  rawPos_.clear();
  liveSmoother_.clear();
  aux_.clear();
  predicted_.clear();
  velocity_ = {};
  startTaperScale_ = 1.0f;
  endTaperLength_ = 0.0f;
  snappedShape_ = ShapeType::None;
  baseShape_ = RecognizedShape{};
  currentShape_ = RecognizedShape{};
  correctionReport_ = CorrectionReport{};
  filter_.reset();
  finished_ = false;
  geomValid_ = false;
  stableGeom_.clear();
  tailGeom_.clear();
  stableState_ = {};
  stableSegments_ = 0;
  prevTailBounds_ = Rect();
  live_ = {};
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

void StrokeBuilder::begin(const InputPoint& p, uint32_t seed) {
  if (hasPendingBrush_) {
    brush_ = pendingBrush_;
    hasPendingBrush_ = false;
  }
  start(p, seed != 0 ? seed
                     : hash32(static_cast<uint32_t>(p.time * 1000.0),
                              static_cast<uint32_t>(p.pos.x * 31.0f + p.pos.y * 17.0f)));
}

void StrokeBuilder::start(const InputPoint& p, uint32_t seed) {
  resetState();
  active_ = true;
  const BrushDynamics& dyn = brush_.dynamics;
  filter_.setParams(p.source == InputSource::Pencil ? dyn.smoothing.pencil : dyn.smoothing.touch);
  stabilizer_.setParams(dyn.smoothing.stabilizer);
  // 글씨 보정's live part: the ink behind the pen settles into the corrected
  // curve while writing (GoodNotes-style), instead of a lagging average.
  if (dyn.correction.liveStabilization) liveSmoother_.reset(dyn.correction, unitsPerViewPoint(), dyn.width);
  startTime_ = lastInputTime_ = lastFilterTime_ = p.time;
  seed_ = seed;

  raw_.push_back({p, (p.flags & kInputPressureExpectsUpdate) != 0});
  Vec2 f = filter_.filter(p.pos, 0.0f, viewScale_);
  stabilizer_.reset(f, p.time, 0, unitsPerViewPoint());

  Aux a;
  a.time = p.time;
  a.input = 0;
  a.awaiting = raw_[0].pressureAwaiting;
  a.rawPressure = pressureFor(p, 0.0f);
  a.filteredPressure = a.rawPressure;
  applyTilt(a, p);
  StrokePoint sp;
  sp.pos = f;
  sp.azimuth = p.azimuth;
  sp.time = 0.0f;
  points_.push_back(sp);
  rawPos_.push_back(f);
  aux_.push_back(a);
  computeAttributes(0);

  holdAnchor_ = p.pos;
  holdAnchorTime_ = p.time;
  lastPen_ = f;
}

void StrokeBuilder::addPoints(const InputPoint* pts, size_t count) {
  for (size_t i = 0; i < count; ++i) addPoint(pts[i]);
}

void StrokeBuilder::addPoint(const InputPoint& in) {
  if (!active_) return;
  InputPoint p = in;
  if (p.time <= lastInputTime_) p.time = lastInputTime_ + 1e-4;  // enforce monotonic time
  lastInputTime_ = p.time;
  const uint32_t idx = static_cast<uint32_t>(raw_.size());
  raw_.push_back({p, (p.flags & kInputPressureExpectsUpdate) != 0});

  if (distance(p.pos, holdAnchor_) * viewScale_ > brush_.dynamics.holdTolerance) {
    holdAnchor_ = p.pos;
    holdAnchorTime_ = p.time;
  }

  float dt = static_cast<float>(p.time - lastFilterTime_);
  lastFilterTime_ = p.time;
  Vec2 f = filter_.filter(p.pos, dt, viewScale_);

  lastPen_ = f;
  if (snapped()) {
    updateSnappedShape(f);
    return;
  }
  processFiltered(f, p.time, idx);
  if (replaying_) return;  // pen-up rebuild: nothing is shown, nothing can snap
  liveSmoother_.update(rawPos_, points_);

  predicted_.clear();  // stale; the platform sends a fresh prediction per event
  if (brush_.dynamics.builtInPrediction) buildPrediction();
  tick(p.time);
}

void StrokeBuilder::processFiltered(Vec2 pos, double time, uint32_t inputIndex) {
  scratchStab_.clear();
  stabilizer_.push(pos, time, inputIndex, scratchStab_);
  for (const StabilizedSample& s : scratchStab_) appendControl(s.pos, s.time, s.source);
}

void StrokeBuilder::appendControl(Vec2 pos, double time, uint32_t inputIndex) {
  const BrushDynamics& dyn = brush_.dynamics;
  const InputPoint& in = raw_[inputIndex].input;
  const size_t lastIndex = points_.size() - 1;
  const float d = distance(pos, points_[lastIndex].pos);

  if (d * viewScale_ < dyn.minPointDistance) {
    // Pen (almost) at rest: don't add geometry, but follow pressure / tilt so
    // pressing harder in place still grows the dot. Ink already deposited does
    // not shrink when the pen eases off (lift-off), hence the max.
    Aux& last = aux_[lastIndex];
    last.rawPressure = std::max(last.rawPressure, pressureFor(in, last.speed));
    last.input = inputIndex;
    last.awaiting = raw_[inputIndex].pressureAwaiting;
    applyTilt(last, in);
    points_[lastIndex].azimuth = in.azimuth;
    recomputeFrom(lastIndex);
    return;
  }

  const Aux& prev = aux_[lastIndex];
  const float dt = std::max(static_cast<float>(time - prev.time), 1e-4f);
  const float instSpeed = d * viewScale_ / dt;
  Aux a;
  a.dt = dt;
  a.time = time;
  a.input = inputIndex;
  a.awaiting = raw_[inputIndex].pressureAwaiting;
  a.dist = prev.dist + d;
  a.speed = lerp(prev.speed, instSpeed, emaAlpha(dyn.smoothing.speedTau, dt));
  float speedT = clamp01(a.speed / std::max(dyn.velocityReference, 1.0f));
  a.velocityFactor = 1.0f - dyn.velocityThinning * easeOutQuad(speedT);
  a.rawPressure = pressureFor(in, a.speed);
  applyTilt(a, in);
  velocity_ = lerp(velocity_, (pos - points_[lastIndex].pos) / dt, emaAlpha(0.03f, dt));

  StrokePoint sp;
  sp.pos = pos;
  sp.azimuth = in.azimuth;
  sp.time = static_cast<float>(time - startTime_);
  points_.push_back(sp);
  rawPos_.push_back(pos);
  aux_.push_back(a);
  computeAttributes(points_.size() - 1);
}

float StrokeBuilder::pressureFor(const InputPoint& in, float speed) const {
  if (in.source == InputSource::Pencil && in.hasPressure()) {
    float p = clamp01(in.pressure);
    float s = clamp01(brush_.dynamics.pressureSensitivity);
    if (std::fabs(s - 0.5f) < 1e-4f) return p;
    return clamp01(std::pow(p, std::pow(3.0f, 1.0f - 2.0f * s)));
  }
  // No pressure sensor: emulate a pen that is pressed a bit harder when moving
  // slowly — keeps finger / mouse strokes from looking mechanical.
  const BrushDynamics& dyn = brush_.dynamics;
  float t = smoothstep(0.0f, 1.0f, clamp01(speed / std::max(dyn.velocityReference, 1.0f)));
  float effect = dyn.simulatedPressureSpeedEffect;
  return clamp01(dyn.simulatedPressure * lerp(1.0f + 0.5f * effect, 1.0f - effect, t));
}

void StrokeBuilder::applyTilt(Aux& a, const InputPoint& in) const {
  const TiltParams& tp = brush_.dynamics.tilt;
  if (!tp.enabled || !in.hasTilt()) {
    a.tiltAmount = 0.0f;
    a.tiltWidth = 1.0f;
    a.tiltOpacity = 1.0f;
    return;
  }
  float amount = smoothstep(tp.startAltitude, tp.fullAltitude, in.altitude);
  a.tiltAmount = amount;
  a.tiltWidth = lerp(1.0f, tp.maxWidthScale, amount);
  a.tiltOpacity = lerp(1.0f, tp.minOpacityScale, amount);
}

void StrokeBuilder::computeAttributes(size_t i) {
  const BrushDynamics& dyn = brush_.dynamics;
  Aux& a = aux_[i];
  if (i == 0) {
    a.filteredPressure = a.rawPressure;
  } else {
    a.filteredPressure =
        lerp(aux_[i - 1].filteredPressure, a.rawPressure, emaAlpha(dyn.smoothing.pressureTau, a.dt));
  }
  float p = dyn.pressureCurve.evaluate(a.filteredPressure);
  float w = dyn.width * lerp(dyn.pressureWidthMin, dyn.pressureWidthMax, p) * a.velocityFactor *
            a.tiltWidth * taperFactor(i);
  StrokePoint& sp = points_[i];
  sp.width = std::max(w, dyn.minWidth);
  sp.alpha = clamp01(lerp(dyn.pressureOpacityMin, dyn.pressureOpacityMax, p) * a.tiltOpacity);
  sp.pressure = p;
  sp.tilt = a.tiltAmount;
}

void StrokeBuilder::recomputeFrom(size_t i) {
  for (size_t j = i; j < points_.size(); ++j) computeAttributes(j);
}

float StrokeBuilder::startTaperLength() const {
  return brush_.dynamics.taper.startLength * brush_.dynamics.width * startTaperScale_;
}

float StrokeBuilder::taperFactor(size_t i) const {
  const TaperParams& tp = brush_.dynamics.taper;
  float f = 1.0f;
  float ls = startTaperLength();
  if (ls > 0.0f) f *= lerp(tp.minScale, 1.0f, easeOutQuad(aux_[i].dist / ls));
  // The end taper and the lift-off thinning shape the same tip: the thinner wins.
  float end = aux_[i].liftScale;
  if (endTaperLength_ > 0.0f) {
    float fromEnd = aux_.back().dist - aux_[i].dist;
    end = std::min(end, lerp(tp.minScale, 1.0f, easeOutQuad(fromEnd / endTaperLength_)));
  }
  return f * end;
}

// ---------------------------------------------------------------------------
// Prediction & estimated properties
// ---------------------------------------------------------------------------

void StrokeBuilder::setPredictedPoints(const InputPoint* pts, size_t count) {
  predicted_.clear();
  if (!active_ || snapped() || points_.empty()) return;
  // A stabilized stroke intentionally trails the pen; predicting would defeat it.
  if (stabilizer_.params().mode != StabilizerMode::None) return;
  OneEuroFilter2D f = filter_;  // copy: prediction must not disturb the real filter
  double lastT = lastFilterTime_;
  Vec2 lastPos = points_.back().pos;
  for (size_t i = 0; i < count; ++i) {
    const InputPoint& in = pts[i];
    float dt = std::max(static_cast<float>(in.time - lastT), 1e-4f);
    lastT = std::max(lastT, in.time);
    Vec2 q = f.filter(in.pos, dt, viewScale_);
    if (distance(q, lastPos) * viewScale_ < brush_.dynamics.minPointDistance) continue;
    StrokePoint sp = points_.back();
    sp.pos = q;
    sp.flags = 0;
    sp.time = static_cast<float>(in.time - startTime_);
    predicted_.push_back(sp);
    lastPos = q;
  }
}

void StrokeBuilder::clearPredicted() { predicted_.clear(); }

void StrokeBuilder::buildPrediction() {
  predicted_.clear();
  if (!active_ || snapped() || points_.empty()) return;
  if (stabilizer_.params().mode != StabilizerMode::None) return;
  const BrushDynamics& dyn = brush_.dynamics;
  if (length(velocity_) * viewScale_ < 60.0f) return;  // nothing to hide when slow
  Vec2 disp = velocity_ * dyn.predictionHorizon;
  float maxLen = std::max(dyn.width * 4.0f, 12.0f * unitsPerViewPoint());
  if (length(disp) > maxLen) disp = normalize(disp) * maxLen;
  const StrokePoint base = points_.back();
  for (float k : {0.5f, 1.0f}) {
    StrokePoint sp = base;
    sp.pos = base.pos + disp * k;
    sp.time = base.time + dyn.predictionHorizon * k;
    sp.flags = 0;
    predicted_.push_back(sp);
  }
}

bool StrokeBuilder::updateEstimatedProperties(uint64_t updateId, float pressure, float altitude,
                                              float azimuth) {
  if ((!active_ && !finished_) || updateId == 0) return false;
  size_t r = raw_.size();
  bool found = false;
  while (r-- > 0) {
    if (raw_[r].input.updateId == updateId) {
      found = true;
      break;
    }
    if (raw_.size() - r > 1024) break;
  }
  if (!found) return false;
  InputPoint& in = raw_[r].input;
  if (pressure >= 0.0f) in.pressure = pressure;
  if (altitude >= 0.0f) {
    in.altitude = altitude;
    in.azimuth = azimuth;
  }
  raw_[r].pressureAwaiting = false;
  if (snapped()) return true;  // snapped shapes have uniform attributes

  size_t first = static_cast<size_t>(-1);
  for (size_t i = aux_.size(); i-- > 0;) {
    if (aux_[i].input < r) break;  // inputs are monotonic along the stroke
    if (aux_[i].input == r) {
      aux_[i].awaiting = false;
      aux_[i].rawPressure = pressureFor(in, aux_[i].speed);
      applyTilt(aux_[i], in);
      points_[i].azimuth = in.azimuth;
      first = i;
    }
  }
  if (first != static_cast<size_t>(-1)) recomputeFrom(first);
  return true;
}

// ---------------------------------------------------------------------------
// Draw-and-hold shape snapping
// ---------------------------------------------------------------------------

bool StrokeBuilder::tick(double now) {
  const BrushDynamics& dyn = brush_.dynamics;
  if (!active_ || snapped() || !dyn.snapOnHold) return false;
  if (now - holdAnchorTime_ < dyn.holdDuration) return false;
  if (aux_.back().dist * viewScale_ < kMinSnapSizeView) return false;
  if (trySnap()) return true;
  holdAnchorTime_ = 1e300;  // don't retry until the pen moves again
  return false;
}

bool StrokeBuilder::trySnap() {
  if (points_.size() < 3) return false;
  std::vector<Vec2> path;
  path.reserve(points_.size());
  for (const StrokePoint& p : points_) path.push_back(p.pos);
  ShapeRecognizerOptions opts;
  opts.minSize = kMinSnapSizeView * unitsPerViewPoint();
  RecognizedShape shape = recognizeShape(path, opts);
  if (shape.type == ShapeType::None) return false;

  // Uniform attributes from the body of the stroke (tapered ends excluded).
  std::vector<float> widths, alphas, pressures;
  float total = aux_.back().dist;
  for (size_t i = 0; i < points_.size(); ++i) {
    if (aux_[i].dist < total * 0.1f || aux_[i].dist > total * 0.9f) continue;
    widths.push_back(points_[i].width);
    alphas.push_back(points_[i].alpha);
    pressures.push_back(points_[i].pressure);
  }
  if (widths.empty()) {
    for (const StrokePoint& p : points_) {
      widths.push_back(p.width);
      alphas.push_back(p.alpha);
      pressures.push_back(p.pressure);
    }
  }
  StrokePoint templ = points_[points_.size() / 2];
  templ.width = median(widths);
  templ.alpha = median(alphas);
  templ.pressure = median(pressures);
  templ.time = 0.0f;
  templ.flags = 0;

  snapTemplate_ = templ;
  baseShape_ = shape;
  snapPen_ = lastPen_;
  snappedShape_ = shape.type;
  predicted_.clear();
  updateSnappedShape(lastPen_);
  return true;
}

void StrokeBuilder::setShapeConstraint(bool constrained) {
  if (shapeConstraint_ == constrained) return;
  shapeConstraint_ = constrained;
  if (active_ && snapped()) updateSnappedShape(lastPen_);
}

void StrokeBuilder::updateSnappedShape(Vec2 pen) {
  // After snapping, the pen keeps steering the shape until it lifts
  // (QuickShape-style): a line's end follows the pen; other shapes scale and
  // rotate about their anchor so the point under the pen stays under it.
  ShapeRecognizerOptions opts;
  RecognizedShape s = shapeConstraint_ ? regularizeShape(baseShape_, opts, true) : baseShape_;
  if (s.type == ShapeType::Line && s.vertices.size() == 2) {
    s.vertices[1] = shapeConstraint_ ? snapLineEnd(s.vertices[0], pen, 7.5f, 15.0f)
                                     : snapLineEnd(s.vertices[0], pen, opts.angleSnapDegrees);
  } else {
    const bool rotatable = s.type != ShapeType::Circle;
    // The soft rotation dead zone keeps a pure resize from tilting the shape.
    Affine t = dragTransform(s.anchor(), snapPen_, pen, rotatable, 6.0f * kPi / 180.0f);
    s = transformShape(s, t);
  }
  currentShape_ = s;
  points_ = shapeToStrokePoints(s, snapTemplate_);
  rawPos_.clear();
  for (const StrokePoint& p : points_) rawPos_.push_back(p.pos);
  liveSmoother_.clear();
  aux_.assign(points_.size(), Aux{});
  for (size_t i = 1; i < points_.size(); ++i)
    aux_[i].dist = aux_[i - 1].dist + distance(points_[i - 1].pos, points_[i].pos);
  invalidateGeometry();
}

void StrokeBuilder::applyCorrection() {
  const CorrectionParams& cp = brush_.dynamics.correction;
  if (!cp.enabled() || points_.size() < 3) return;
  if (!correctStroke(points_, cp, unitsPerViewPoint(), &correctionReport_)) return;
  aux_[0].dist = 0.0f;
  for (size_t i = 1; i < points_.size(); ++i)
    aux_[i].dist = aux_[i - 1].dist + distance(points_[i - 1].pos, points_[i].pos);
}

// ---------------------------------------------------------------------------
// Pen-up
// ---------------------------------------------------------------------------

void StrokeBuilder::end(const InputPoint& last) {
  addPoint(last);
  end();
}

void StrokeBuilder::end() {
  if (!active_) return;
  predicted_.clear();
  if (!snapped()) {
    cutLiftTrails();
    scratchStab_.clear();
    stabilizer_.flush(scratchStab_);
    for (const StabilizedSample& s : scratchStab_) appendControl(s.pos, s.time, s.source);
    // Finish exactly under the pen (removes the 1€ filter's residual lag).
    const StabilizerParams& sp = stabilizer_.params();
    if (sp.mode == StabilizerMode::None || sp.catchUp) {
      const uint32_t lastIdx = static_cast<uint32_t>(raw_.size() - 1);
      appendControl(raw_[lastIdx].input.pos, raw_[lastIdx].input.time, lastIdx);
    }
    // Hooks and correction work on the pen's own path, not on the live-smoothed
    // preview of it (which would smooth twice). The preview used the same
    // smoothing as the correction, so the stroke does not jump at pen-up.
    if (liveSmoother_.active()) {
      for (size_t i = 0; i < points_.size(); ++i) points_[i].pos = rawPos_[i];
      liveSmoother_.clear();
    }
    thinLiftOff();
    removeHooks();
    applyCorrection();
    finalizeTapers();
  }
  active_ = false;
  finished_ = true;
  invalidateGeometry();
}

void StrokeBuilder::cancel() {
  resetState();
  active_ = false;
  finished_ = false;
}

void StrokeBuilder::dropFront(size_t count) {
  if (count == 0 || count >= points_.size()) return;
  points_.erase(points_.begin(), points_.begin() + static_cast<long>(count));
  rawPos_.erase(rawPos_.begin(), rawPos_.begin() + static_cast<long>(count));
  aux_.erase(aux_.begin(), aux_.begin() + static_cast<long>(count));
  const float d0 = aux_[0].dist;
  for (Aux& a : aux_) a.dist -= d0;
  aux_[0].dt = 0.0f;
}

namespace {
/// `p` runs towards a stroke end whose last `low` points are the lift run.
/// Returns how many points to keep: all of them while the run continues the
/// course the stroke had before it (heading + curvature), otherwise up to
/// where it swerves away.
size_t liftKeepCount(const std::vector<Vec2>& p, size_t low, float lookBack, float minSeg) {
  const size_t n = p.size();
  if (low == 0 || low + 2 > n) return n;
  const size_t base = n - low - 1;  // last point of the stroke's body
  auto back = [&](size_t from) {
    float acc = 0.0f;
    size_t i = from;
    while (i > 0 && acc < lookBack) {
      acc += distance(p[i], p[i - 1]);
      --i;
    }
    return acc >= 0.5f * lookBack ? i : from;
  };
  const size_t m1 = back(base);
  if (m1 == base) return n;  // nothing to compare against
  const float l1 = distance(p[m1], p[base]);
  const Vec2 h1 = normalize(p[base] - p[m1], {0.0f, 0.0f});
  if (lengthSq(h1) == 0.0f) return n;
  float kappa = 0.0f;  // turning rate before the run, rad per unit
  const size_t m2 = back(m1);
  if (m2 != m1) {
    const float l0 = distance(p[m2], p[m1]);
    const Vec2 h0 = normalize(p[m1] - p[m2], h1);
    kappa = std::atan2(cross(h0, h1), dot(h0, h1)) / std::max(0.5f * (l0 + l1), 1e-4f);
  }
  // On course = anywhere between going straight on and keeping the turn the
  // stroke had (a corner just before the run must not read as a curve), with
  // ~32 degrees of slack either side.
  const float kSlack = 0.56f;
  float s = 0.5f * l1;  // arc length from the middle of the h1 chord
  size_t anchor = base;
  for (size_t j = base + 1; j < n; ++j) {
    const Vec2 d = p[j] - p[anchor];
    const float len = length(d);
    if (len < minSeg) continue;
    const float rot = clamp(kappa * (s + 0.5f * len), -1.6f, 1.6f);
    const float turn = std::atan2(cross(h1, d), dot(h1, d));
    if (turn < std::min(rot, 0.0f) - kSlack || turn > std::max(rot, 0.0f) + kSlack) return anchor + 1;
    s += len;
    anchor = j;
  }
  return n;
}
}  // namespace

float StrokeBuilder::liftThreshold() const {
  // See BrushDynamics::liftTrim. Relative to the stroke's own pressure, so a
  // light hand is left alone. 0 = no lift handling for this stroke.
  const BrushDynamics& dyn = brush_.dynamics;
  if (dyn.liftTrim <= 0.0f || raw_.size() < 6) return 0.0f;
  std::vector<float> pr(raw_.size());
  for (size_t i = 0; i < raw_.size(); ++i) {
    const InputPoint& in = raw_[i].input;
    if (in.source != InputSource::Pencil || !in.hasPressure()) return 0.0f;
    pr[i] = clamp01(in.pressure);
  }
  return std::max(dyn.liftTrim * median(pr), 0.01f);
}

void StrokeBuilder::cutLiftTrails() {
  // Works on the raw samples: the 1€ filter rounds a swerve into a gentle
  // bend and smears it over the samples that follow. The stroke is then
  // rebuilt from the samples that remain, so no trace of the trail is left in
  // the filtered path either.
  const float threshold = liftThreshold();
  if (threshold <= 0.0f) return;
  const size_t n = raw_.size();
  std::vector<float> dist(n, 0.0f);
  for (size_t i = 1; i < n; ++i) dist[i] = dist[i - 1] + distance(raw_[i - 1].input.pos, raw_[i].input.pos);
  const float total = dist[n - 1];
  if (total * viewScale_ < 8.0f) return;  // dots and tiny ticks stay whole

  const float usual = threshold / brush_.dynamics.liftTrim;  // the median pressure
  const double window = brush_.dynamics.liftWindow;
  const float maxRun = 0.3f * total;  // per end: the body is never part of a lift
  const float lookBack = 4.0f * unitsPerViewPoint();
  const float minSeg = 1.5f * unitsPerViewPoint();  // long enough to ignore jitter

  // Seen from one end (k = 0 is the tip): the lift run, extended back to where
  // the pressure began to collapse — falling steadily from the stroke's usual
  // level within a few samples. That is where a swerve is looked for; before
  // it the pen was writing. Returns how many samples to drop at that end.
  std::vector<Vec2> path(n);
  auto trail = [&](bool atStart, float thr) -> size_t {
    auto at = [&](size_t k) { return atStart ? k : n - 1 - k; };
    auto pr = [&](size_t k) { return clamp01(raw_[at(k)].input.pressure); };
    auto timeFromTip = [&](size_t k) { return std::fabs(raw_[at(k)].input.time - raw_[at(0)].input.time); };
    auto distFromTip = [&](size_t k) { return atStart ? dist[at(k)] : total - dist[at(k)]; };
    size_t run = 0;
    while (run + 2 < n && pr(run) < thr && timeFromTip(run) <= window && distFromTip(run + 1) <= maxRun) ++run;
    if (run == 0) return 0;
    const double t0 = timeFromTip(run - 1);
    while (run + 2 < n && pr(run) < 0.85f * usual && pr(run) >= pr(run - 1) - 0.01f &&
           timeFromTip(run) - t0 <= 0.04 && distFromTip(run + 1) <= maxRun)
      ++run;
    for (size_t k = 0; k < n; ++k) path[n - 1 - k] = raw_[at(k)].input.pos;
    return n - liftKeepCount(path, run, lookBack, minSeg);
  };
  const size_t dropEnd = trail(false, threshold);
  // Touch-down is judged more cautiously: a pen usually lands where the stroke
  // is meant to begin.
  const size_t dropStart = trail(true, 0.5f * threshold);
  if (dropEnd == 0 && dropStart == 0) return;
  if (dropStart + dropEnd + 4 > n) return;

  std::vector<RawSample> kept(raw_.begin() + static_cast<long>(dropStart), raw_.end() - static_cast<long>(dropEnd));
  const uint32_t seed = seed_;
  replaying_ = true;
  start(kept.front().input, seed);
  for (size_t i = 1; i < kept.size(); ++i) addPoint(kept[i].input);
  replaying_ = false;
  for (size_t i = 0; i < kept.size(); ++i) raw_[i].pressureAwaiting = kept[i].pressureAwaiting;
  for (Aux& a : aux_) a.awaiting = raw_[a.input].pressureAwaiting;
}

void StrokeBuilder::thinLiftOff() {
  // The lift that stays on course is kept so joins stay closed; it thins out
  // with the falling pressure (never thickening again towards the tip). A pen
  // that stops before lifting has all its low-pressure samples on one spot and
  // keeps its round end.
  const float threshold = liftThreshold();
  const size_t n = points_.size();
  if (threshold <= 0.0f || n < 4) return;
  if (aux_.back().dist * viewScale_ < 8.0f) return;
  auto pr = [&](size_t i) { return clamp01(raw_[aux_[i].input].input.pressure); };
  const double tEnd = aux_[n - 1].time;
  size_t first = n;
  while (first > 2 && pr(first - 1) < threshold && tEnd - aux_[first - 1].time <= brush_.dynamics.liftWindow &&
         aux_.back().dist - aux_[first - 2].dist <= 0.3f * aux_.back().dist)
    --first;
  float scale = 1.0f;
  for (size_t i = first; i < n; ++i) {
    scale = std::min(scale, lerp(brush_.dynamics.liftThinning, 1.0f, smoothstep(0.0f, 1.0f, pr(i) / threshold)));
    aux_[i].liftScale = scale;
  }
}

void StrokeBuilder::removeHooks() {
  // A hook is a sharp direction change confined to the last (or first) ~0.6 mm
  // of the stroke: the nib flicking as the pen lifts, or skidding on touch-down.
  // Because the 1€ filter rounds a raw reversal into a bend, we look for the
  // first segment inside that tiny window that deviates strongly from the
  // stroke's heading, rather than for an exact back-track. Real letter features
  // are far larger than the window, so handwriting is never altered.
  const size_t n = points_.size();
  if (n < 5) return;
  const float H = brush_.dynamics.hookLength * unitsPerViewPoint();
  if (H <= 0.0f) return;
  const float total = aux_.back().dist;
  if (total < 6.0f * H) return;
  const float kCos = 0.57f;  // > ~55° away from the heading

  // --- End hook ---
  {
    size_t k = n - 1;  // first point inside the tail window
    while (k > 0 && total - aux_[k - 1].dist <= H) --k;
    const size_t base = k > 0 ? k - 1 : 0;
    size_t m = base;
    while (m > 0 && aux_[base].dist - aux_[m].dist < 2.0f * H) --m;
    const Vec2 heading = normalize(points_[base].pos - points_[m].pos, {0.0f, 0.0f});
    if (lengthSq(heading) > 0.0f) {
      for (size_t j = base; j + 1 < n; ++j) {
        Vec2 d = normalize(points_[j + 1].pos - points_[j].pos, heading);
        if (dot(d, heading) < kCos) {
          points_.resize(j + 1);
          rawPos_.resize(j + 1);
          aux_.resize(j + 1);
          break;
        }
      }
    }
  }

  // --- Start hook ---
  if (points_.size() >= 5) {
    const size_t cnt = points_.size();
    size_t k = 0;  // last point inside the head window
    while (k + 1 < cnt && aux_[k + 1].dist <= H) ++k;
    const size_t base = std::min(k + 1, cnt - 1);
    size_t m = base;
    while (m + 1 < cnt && aux_[m].dist - aux_[base].dist < 2.0f * H) ++m;
    const Vec2 heading = normalize(points_[m].pos - points_[base].pos, {0.0f, 0.0f});
    if (lengthSq(heading) > 0.0f) {
      for (size_t j = base; j > 0; --j) {
        Vec2 d = normalize(points_[j].pos - points_[j - 1].pos, heading);
        if (dot(d, heading) < kCos) {
          dropFront(j);
          break;
        }
      }
    }
  }
}

void StrokeBuilder::finalizeTapers() {
  const BrushDynamics& dyn = brush_.dynamics;
  const TaperParams& tp = dyn.taper;
  const float total = aux_.back().dist;
  float ls = tp.startLength * dyn.width;
  float le = tp.endLength * dyn.width;
  if (le > 0.0f && tp.velocityScaledEnd) {
    // Lift-off speed: average over the last few samples (a flick is fast).
    float v = 0.0f;
    size_t cnt = 0;
    for (size_t i = aux_.size(); i-- > 0 && cnt < 4; ++cnt) v += aux_[i].speed;
    v /= static_cast<float>(std::max<size_t>(cnt, 1));
    le *= clamp(v / (0.5f * dyn.velocityReference), 0.35f, 1.6f);
  }
  if (total < 1.5f * dyn.width) {
    // A dot: no tapers, it must stay a round dot.
    startTaperScale_ = 0.0f;
    le = 0.0f;
  } else if (ls + le > 0.85f * total) {
    // Short stroke: shrink both tapers so it never vanishes.
    float k = 0.85f * total / (ls + le);
    startTaperScale_ = k;
    le *= k;
  }
  endTaperLength_ = le;
  recomputeFrom(0);
}

// ---------------------------------------------------------------------------
// Output
// ---------------------------------------------------------------------------

size_t StrokeBuilder::stablePointCount() const {
  const size_t n = points_.size();
  if (!active_) return n;
  if (snapped() || n == 0) return 0;
  size_t s = n - 1;  // the last point can still merge new pressure samples
  if (liveSmoother_.active()) s = std::min(s, liveSmoother_.settled());
  size_t from = n > kAwaitWindow ? n - kAwaitWindow : 0;
  for (size_t i = from; i < n; ++i) {
    if (aux_[i].awaiting && lastInputTime_ - aux_[i].time < kAwaitTimeout) {
      s = std::min(s, i);
      break;
    }
  }
  return s;
}

const LiveGeometry& StrokeBuilder::updateGeometry(const TessellationOptions& opts) {
  Rect dirty;
  live_.stableReset = false;
  const bool optsChanged = opts.pixelsPerUnit != geomOpts_.pixelsPerUnit ||
                           opts.maxChordPixels != geomOpts_.maxChordPixels ||
                           opts.maxAngleDegrees != geomOpts_.maxAngleDegrees ||
                           opts.minStampSpacingPixels != geomOpts_.minStampSpacingPixels;
  if (!geomValid_ || optsChanged) {
    dirty.expand(stableGeom_.bounds);
    stableGeom_.clear();
    stableState_ = {};
    stableSegments_ = 0;
    geomOpts_ = opts;
    geomValid_ = true;
    live_.stableReset = true;
  }
  live_.newCapsules = stableGeom_.capsules.size();
  live_.newNibs = stableGeom_.nibs.size();
  live_.newStamps = stableGeom_.stamps.size();

  const size_t n = points_.size();
  const size_t stablePts = stablePointCount();
  const size_t target = finished_ ? CatmullRom::segmentCount(n) : (stablePts >= 2 ? stablePts - 2 : 0);
  if (target > stableSegments_) {
    scratchGeom_.clear();
    Tessellator::tessellateSegments(brush_.style, seed_, points_.data(), n, stableSegments_, target,
                                    geomOpts_, stableState_, scratchGeom_);
    stableGeom_.append(scratchGeom_);
    dirty.expand(scratchGeom_.bounds);
    stableSegments_ = target;
  }

  tailGeom_.clear();
  combined_.assign(points_.begin(), points_.end());
  combined_.insert(combined_.end(), predicted_.begin(), predicted_.end());
  TessellationState st = stableState_;
  Tessellator::tessellateSegments(brush_.style, seed_, combined_.data(), combined_.size(), stableSegments_,
                                  CatmullRom::segmentCount(combined_.size()), geomOpts_, st, tailGeom_);
  dirty.expand(prevTailBounds_);
  dirty.expand(tailGeom_.bounds);
  prevTailBounds_ = tailGeom_.bounds;

  live_.stable = &stableGeom_;
  live_.tail = &tailGeom_;
  live_.dirty = dirty;
  return live_;
}

Stroke StrokeBuilder::buildStroke() const {
  Stroke s;
  s.style = brush_.style;
  s.seed = seed_;
  s.points = points_;
  s.updateBounds();
  return s;
}

}  // namespace ink
