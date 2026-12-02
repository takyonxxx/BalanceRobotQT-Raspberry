#ifndef PIDAUTOTUNER_H
#define PIDAUTOTUNER_H

#include <QString>
#include <QStringList>
#include <mutex>
#include <atomic>

// -----------------------------------------------------------------------------
// PidAutoTuner — on-line "Twiddle" (coordinate descent) tuner for the pitch
// PID of the balance robot.
//
// How it works:
//   - Started from the mobile app (mPidLearn command) while the robot is
//     balancing on its own (no joystick input, flat hard floor).
//   - Each candidate gain set [Kp, Kd, Ki] is evaluated for a few seconds.
//     During the evaluation window the tuner injects small target-angle
//     DISTURBANCE PULSES (like a virtual joystick push) so the cost function
//     measures exactly the weakness the user reported: recovery from
//     forward/backward command steps.
//   - Cost = tracking error + oscillation (gyro energy) + control effort.
//     A fall during evaluation gives that candidate an infinite cost and the
//     gains revert to the best-known set immediately.
//   - Twiddle shrinks/grows the search deltas until they converge, then the
//     best gains are committed to settings.ini.
//
// Threading model:
//   - begin() / requestStop() / notifyFall() may be called from the BLE (Qt)
//     thread; they only touch atomics.
//   - gains() / disturbance() / feedSample() are called ONLY from the
//     control-loop thread (200 Hz).
//   - Status strings go through a mutex-protected queue and are drained by
//     the BLE telemetry timer.
// -----------------------------------------------------------------------------

class PidAutoTuner
{
public:
    struct Gains {
        float kp;   // e.g. 25.0
        float ki;   // REAL scale (e.g. 0.40 — not the 0..255 UI scale)
        float kd;   // e.g. 0.10
    };

    PidAutoTuner();

    // ---- control (any thread) ----
    void begin(const Gains &current);   // arm the tuner; takes effect next loop
    void requestStop();                 // graceful stop; best gains committed
    void abortNow();                    // immediate stop (control loop not running, e.g. disarmed)
    void notifyFall();                  // robot fell — fail current candidate
    bool isActive() const { return active_.load(); }

    // ---- control-loop thread only ----
    /// Gains the control loop should use this cycle.
    /// During the Recover phase (a candidate was bailed out because the
    /// robot was about to tip) the best-known gains are used so the robot
    /// can catch itself before the next candidate starts.
    Gains gains() const { return phase_ == Phase::Recover ? bestGains_ : currentGains_; }
    /// Target-angle disturbance (deg) to add this cycle. 0 outside pulses.
    float disturbance() const { return disturbanceDeg_; }
    /// Maneuver intensity (settings.ini: learnMoveCmd / learnTurnCmd).
    /// Call before begin(); safe defaults are gentle.
    void setManeuver(int moveCmd, int turnCmd) {
        moveCmd_ = qBound(20, moveCmd, 160);
        turnCmd_ = qBound(10, turnCmd, 50);
    }
    /// Scripted maneuver commands (needSpeed / turn scale). The control loop
    /// applies these while learning so each candidate is tested against REAL
    /// drive/brake and turn transients - the exact situations that were
    /// tipping the robot over ("ileri git...dur" overshoot, turn wobble).
    int motionSpeed() const { return motionSpeedCmd_; }
    int motionTurn()  const { return motionTurnCmd_; }   // >0 = left, <0 = right
    /// Advance the state machine with this loop's measurements.
    /// Returns true when the tuner has just FINISHED (converged, stopped or
    /// aborted); the caller should then read bestGains() and commit them.
    bool feedSample(float angleErrDeg, float gyroRateDps, int pwmAbs,
                    bool userCmdActive);

    Gains bestGains() const { return bestGains_; }

    // ---- status queue (any thread) ----
    QString takeStatus();               // "" when queue empty

private:
    enum class Phase { Idle, Settle, Measure, Recover };

    void  pushStatus(const QString &s);
    void  startCandidate(const Gains &g);
    float clampGain(int idx, float v) const;
    void  applyParamVector();
    void  finish(const char *reason);
    void  evalDone(float cost);
    void  nextTwiddleStep(bool improved);

    // ---- configuration (loops @ 200 Hz) ----
    static constexpr int   SETTLE_LOOPS       = 400;    // 2.0 s
    // Olcum penceresi: her aday GERCEK manevra senaryosuyla sinanir.
    // Zaman cizelgesi (200 Hz loop):
    //   150-450   ileri sur (+MOVE_CMD)     450'de kes -> FREN gecisi
    //   750-1050  geri sur  (-MOVE_CMD)    1050'de kes -> fren gecisi
    //   1350-1500 sola don  (+TURN_CMD)
    //   1650-1800 saga don  (-TURN_CMD)
    //   kalan     bosta toparlanma olcumu
    // Nazik manevralar: amac dusurmek degil, gecisleri OLCMEK. Kisa
    // suruse (0.8 s) + dusuk komut + her kesimden sonra genis toparlanma
    // araligi. Siddet settings.ini'den ayarlanabilir (learnMoveCmd /
    // learnTurnCmd) - robot yine de dusuyorsa degerleri dusur.
    static constexpr int   MEASURE_LOOPS      = 1600;   // 8.0 s
    static constexpr int   FWD_START   = 150,  FWD_END   = 310;   // 0.8 s sur
    static constexpr int   BACK_START  = 600,  BACK_END  = 760;   // 0.8 s sur
    static constexpr int   LEFT_START  = 1050, LEFT_END  = 1150;  // 0.5 s don
    static constexpr int   RIGHT_START = 1300, RIGHT_END = 1400;  // 0.5 s don
    // Erken kurtarma: aday kazançlarla açı hatası bu eşiği aşarsa robot
    // DÜŞMEDEN aday başarısız sayılır, en iyi kazançlara dönülür ve
    // RECOVER_LOOPS boyunca toparlanması beklenir. Öğrenmenin "her seferinde
    // düşerek" yarıda kalmasını önler.
    static constexpr float BAIL_ERR_DEG       = 4.5f;
    // Büyüyen salınım açı hatasından önce gyro hızında görünür.
    static constexpr float BAIL_RATE_DPS      = 160.0f;
    static constexpr int   RECOVER_LOOPS      = 500;    // 2.5 s
    static constexpr int   MAX_EVALS          = 20;     // hard cap (~4 min)
    // Düşme öğrenmeyi BİTİRMEZ: aday elenir, robot kaldırılıp sakinleşince
    // sıradaki adaya geçilir. Toparlanma (Recover) fazı, robot bu kadar döngü
    // kesintisiz sakin kalmadan bitmez (kaldırılırken yeni aday başlamasın).
    static constexpr int   CALM_LOOPS         = 300;    // 1.5 s
    static constexpr float CALM_ERR_DEG       = 2.0f;
    static constexpr float CALM_RATE_DPS      = 50.0f;
    static constexpr int   RECOVER_TIMEOUT    = 4000;   // 20 s sonra yine de devam
    static constexpr float CONVERGE_FRAC      = 0.05f;  // sum(dp)/sum(p)

    // Gain bounds: [kp, kd, ki] order (twiddle tunes kd before ki — damping
    // is what fixes the "falls over after a push" symptom).
    // Sınırlar BU robotun öğrenme kayıtlarından: Kp 53-58 arasında tekrar
    // tekrar devrildi (53.2, 55.6, 58.5), Kd 1.09-1.23'te devrildi, Kd 0.58
    // civarı devrilme sınırına yakındı. Arama bu bölgelere hiç girmez.
    static constexpr float GMIN[3] = { 5.0f, 0.50f, 0.05f };
    // Kd üst sınırı 0.60 → 2.0: düşme kayıtları sönümlemenin (D) P'nin
    // yanında yok denecek kadar küçük kaldığını gösterdi.
    static constexpr float GMAX[3] = { 52.0f, 1.00f, 1.50f };
    // Tek bir öğrenme turu başlangıç değerinden en fazla bu kadar uzaklaşır
    // (gürültülü ölçümle adım adım sürüklenip gitmesin).
    static constexpr float RUN_TRAVEL = 0.15f;

    // ---- twiddle state ----
    float  p_[3]  = {0, 0, 0};      // [kp, kd, ki]
    float  dp_[3] = {0, 0, 0};
    int    paramIdx_{0};            // which param is being perturbed
    int    twiddleStage_{0};        // 0 = trying p+dp, 1 = trying p-dp
    bool   baselineDone_{false};
    float  bestCost_{0.0f};
    int    evalCount_{0};
    int    fallCount_{0};
    float  pBase_{0.0f};            // denenmekte olan parametrenin bozulmadan önceki değeri
    bool   roundFailed_{false};     // bu parametre turunda bir aday devirdi/elendi mi
    // Bir adayın robotu devirdiği/elendiği değerler öğrenilir ve o yönde
    // bir daha o kadar uzağa gidilmez (GMIN/GMAX içinde daralan sınırlar).
    float  lo_[3] = {0, 0, 0};
    float  hi_[3] = {0, 0, 0};
    int    calmCount_{0};
    // Ölçüm gürültüsüne karşı: aynı kazançların maliyeti ölçümden ölçüme
    // çok oynuyor (aynı set bir turda 25, sonrakinde 45). Bu yüzden
    //  - başlangıç (baseline) İKİ kez ölçülüp ortalanır,
    //  - "en iyiden iyi" çıkan aday hemen kabul edilmez; bir kez daha ölçülür
    //    ve iki ölçümün ORTALAMASI en iyiyi geçerse kabul edilir.
    bool   baseHalf_{false};
    bool   confirming_{false};
    float  pendingCost_{0.0f};
    // Robotu deviren en yakın değerler (parametre başına). Bitişte en iyi
    // set bu değerlere %10'dan fazla yaklaşmışsa geri çekilir.
    float  failHi_[3] = {0, 0, 0};
    float  failLo_[3] = {0, 0, 0};

    int    moveCmd_{60};    // nazik varsayilan (needSpeed 0-180 olcegi)
    int    turnCmd_{20};    // nazik varsayilan (turn 0-60 olcegi)
    int    motionSpeedCmd_{0};
    int    motionTurnCmd_{0};

    Gains  currentGains_{25.0f, 0.40f, 0.10f};
    Gains  bestGains_{25.0f, 0.40f, 0.10f};
    Gains  originalGains_{25.0f, 0.40f, 0.10f};

    // ---- evaluation state (control thread) ----
    Phase  phase_{Phase::Idle};
    int    loopCount_{0};
    float  disturbanceDeg_{0.0f};
    double sumErrSq_{0.0};
    double sumRateSq_{0.0};
    double sumPwmSq_{0.0};
    int    nSamples_{0};
    bool   candidateFailed_{false};

    // ---- cross-thread flags ----
    std::atomic<bool> active_{false};
    std::atomic<bool> beginRequest_{false};
    std::atomic<bool> stopRequest_{false};
    std::atomic<bool> fallFlag_{false};
    Gains  beginGains_{25.0f, 0.40f, 0.10f};

    // ---- status queue ----
    std::mutex   statusMutex_;
    QStringList  statusQueue_;
};

#endif // PIDAUTOTUNER_H
