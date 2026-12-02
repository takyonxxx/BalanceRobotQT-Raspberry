#include "pidautotuner.h"
#include <QDebug>
#include <cmath>
#include <cstdio>
#include <algorithm>
#include <limits>

// Out-of-class definitions for the constexpr arrays (ODR-used in clamp).
constexpr float PidAutoTuner::GMIN[3];
constexpr float PidAutoTuner::GMAX[3];

PidAutoTuner::PidAutoTuner() = default;

// ---------------------------------------------------------------------------
// Control (any thread)
// ---------------------------------------------------------------------------

void PidAutoTuner::begin(const Gains &current)
{
    if (active_.load()) return;
    beginGains_ = current;
    beginRequest_.store(true);
    active_.store(true);
    pushStatus(QString::asprintf(
        "LEARN start (drive/brake/turn maneuvers) Kp=%.1f Ki=%.2f Kd=%.3f",
        current.kp, current.ki, current.kd));
}

void PidAutoTuner::requestStop()
{
    if (!active_.load()) return;
    stopRequest_.store(true);
}

// Kontrol döngüsü çalışmıyorken (disarmed) durdurma: feedSample hiç
// çağrılmayacağı için stopRequest orada işlenemez - burada anında kapat.
// Yalnızca disarmed durumda çağrılır; kontrol thread'i o sırada tuner'a
// dokunmadığından yarış yoktur.
void PidAutoTuner::abortNow()
{
    if (!active_.load()) return;
    phase_ = Phase::Idle;
    disturbanceDeg_ = 0.0f;
    motionSpeedCmd_ = 0;
    motionTurnCmd_  = 0;
    active_.store(false);
    stopRequest_.store(false);
    fallFlag_.store(false);
    pushStatus("LEARN done (aborted while disarmed)");
}

void PidAutoTuner::notifyFall()
{
    if (!active_.load()) return;
    fallFlag_.store(true);
}

// ---------------------------------------------------------------------------
// Status queue
// ---------------------------------------------------------------------------

void PidAutoTuner::pushStatus(const QString &s)
{
    std::lock_guard<std::mutex> lk(statusMutex_);
    statusQueue_.append(s);
    // Keep the queue bounded; BLE drains one per telemetry tick.
    while (statusQueue_.size() > 12) statusQueue_.removeFirst();
    qDebug().noquote() << "[PIDLEARN]" << s;
}

QString PidAutoTuner::takeStatus()
{
    std::lock_guard<std::mutex> lk(statusMutex_);
    if (statusQueue_.isEmpty()) return QString();
    return statusQueue_.takeFirst();
}

// ---------------------------------------------------------------------------
// Internal helpers (control thread)
// ---------------------------------------------------------------------------

float PidAutoTuner::clampGain(int idx, float v) const
{
    return std::clamp(v, lo_[idx], hi_[idx]);
}

void PidAutoTuner::applyParamVector()
{
    currentGains_.kp = clampGain(0, p_[0]);
    currentGains_.kd = clampGain(1, p_[1]);
    currentGains_.ki = clampGain(2, p_[2]);
}

void PidAutoTuner::startCandidate(const Gains &g)
{
    currentGains_ = g;
    phase_ = Phase::Settle;
    loopCount_ = 0;
    disturbanceDeg_ = 0.0f;
    motionSpeedCmd_ = 0;
    motionTurnCmd_  = 0;
    sumErrSq_ = 0.0;
    sumRateSq_ = 0.0;
    sumPwmSq_ = 0.0;
    nSamples_ = 0;
    candidateFailed_ = false;
}

void PidAutoTuner::finish(const char *reason)
{
    phase_ = Phase::Idle;
    disturbanceDeg_ = 0.0f;
    motionSpeedCmd_ = 0;
    motionTurnCmd_  = 0;
    // Uçurum payı: en iyi set, robotu deviren bir değere %10'dan yakınsa
    // geri çekilir (devrilme sınırının hemen dibinde çalışmasın).
    {
        float v[3] = { bestGains_.kp, bestGains_.kd, bestGains_.ki };
        static const char *nm[3] = { "Kp", "Kd", "Ki" };
        for (int k = 0; k < 3; ++k) {
            const float before = v[k];
            if (failHi_[k] > 0.0f && v[k] > 0.90f * failHi_[k]) v[k] = 0.90f * failHi_[k];
            if (failLo_[k] > 0.0f && v[k] < 1.10f * failLo_[k]) v[k] = 1.10f * failLo_[k];
            v[k] = std::clamp(v[k], GMIN[k], GMAX[k]);
            if (v[k] != before)
                pushStatus(QString::asprintf("safety margin: %s %.3f -> %.3f (fell at %.3f)",
                    nm[k], before, v[k], v[k] < before ? failHi_[k] : failLo_[k]));
        }
        bestGains_.kp = v[0]; bestGains_.kd = v[1]; bestGains_.ki = v[2];
    }
    currentGains_ = bestGains_;
    active_.store(false);
    stopRequest_.store(false);
    fallFlag_.store(false);
    pushStatus(QString::asprintf(
        "LEARN done (%s) best=%.1f Kp=%.1f Ki=%.2f Kd=%.3f",
        reason, bestCost_, bestGains_.kp, bestGains_.ki, bestGains_.kd));
}

// Twiddle bookkeeping after each candidate evaluation.
void PidAutoTuner::evalDone(float cost)
{
    evalCount_++;

    if (!baselineDone_) {
        // The STARTING gains are measured TWICE and averaged — this is the
        // reference the search has to beat, so it must not be a lucky/unlucky
        // single sample.
        if (!baseHalf_) {
            baseHalf_ = true;
            pendingCost_ = cost;
            pushStatus(QString::asprintf("baseline 1/2 cost=%.1f", cost));
            startCandidate(currentGains_);
            return;
        }
        cost = 0.5f * (pendingCost_ + cost);
        baselineDone_ = true;
        bestCost_ = cost;
        bestGains_ = currentGains_;
        pushStatus(QString::asprintf("baseline cost=%.1f", cost));
        // Begin perturbing param 0 (Kp), stage 0 (p+dp).
        paramIdx_ = 0;
        twiddleStage_ = 0;
        roundFailed_ = false;
        pBase_ = p_[paramIdx_];
        p_[paramIdx_] = clampGain(paramIdx_, pBase_ + dp_[paramIdx_]);
        if (p_[paramIdx_] - pBase_ <= 0.25f * dp_[paramIdx_]) {
            // Artı yönde yer yok (üst sınırdayız): doğrudan eksi yönü dene.
            p_[paramIdx_] = clampGain(paramIdx_, pBase_ - dp_[paramIdx_]);
            twiddleStage_ = 1;
        }
        applyParamVector();
        startCandidate(currentGains_);
        return;
    }

    // En iyiden iyi görünen aday: hemen kabul etme, bir kez daha ölç.
    if (std::isfinite(cost) && !confirming_ && cost < bestCost_) {
        confirming_ = true;
        pendingCost_ = cost;
        pushStatus(QString::asprintf(
            "eval %d/%d p%d%s cost=%.1f best=%.1f - looks better, measuring again",
            evalCount_, MAX_EVALS, paramIdx_, twiddleStage_ == 0 ? "+" : "-", cost, bestCost_));
        if (evalCount_ >= MAX_EVALS) { finish("max evals"); return; }
        startCandidate(currentGains_);
        return;
    }
    char avgNote[48] = "";
    bool bothBetter = false;
    if (confirming_) {
        confirming_ = false;
        if (std::isfinite(cost)) {
            // Logda iki ölçüm de görünsün: "(avg of 28.8, 41.4)"
            snprintf(avgNote, sizeof(avgNote), " (avg of %.1f, %.1f)", pendingCost_, cost);
            // Kabul için İKİ ölçümün de en iyiyi geçmesi gerekir: biri 30
            // biri 58 çıkan aday (ortalaması iyi görünse bile) güvenilmezdir.
            bothBetter = pendingCost_ < bestCost_ && cost < bestCost_;
            cost = 0.5f * (pendingCost_ + cost);   // iki ölçümün ortalaması
        }
    }

    // Aday robotu devirdi / elendi: bu değeri o yönün yeni sınırı yap
    // (denenen değer ile başlangıcın ortası) - aynı yere tekrar gidilmesin.
    if (!std::isfinite(cost)) {
        roundFailed_ = true;
        const float mid = 0.5f * (pBase_ + p_[paramIdx_]);
        const float failed = p_[paramIdx_];
        if (failed > pBase_) {
            hi_[paramIdx_] = std::min(hi_[paramIdx_], mid);
            if (failHi_[paramIdx_] <= 0.0f || failed < failHi_[paramIdx_]) failHi_[paramIdx_] = failed;
        } else if (failed < pBase_) {
            lo_[paramIdx_] = std::max(lo_[paramIdx_], mid);
            if (failed > failLo_[paramIdx_]) failLo_[paramIdx_] = failed;
        }
    }

    bool improved = std::isfinite(cost) && bothBetter && (cost < bestCost_);
    if (improved) {
        bestCost_ = cost;
        bestGains_ = currentGains_;
    }

    // Elenen (düşen / erken kesilen) adayın ölçülmüş bir maliyeti yoktur;
    // sayı yerine FAIL yazılır (eskiden yanıltıcı biçimde -1.0 görünüyordu).
    char costTxt[16];
    if (std::isfinite(cost)) snprintf(costTxt, sizeof(costTxt), "%.1f", cost);
    else                     snprintf(costTxt, sizeof(costTxt), "FAIL");
    pushStatus(QString::asprintf(
        "eval %d/%d p%d%s tried Kp=%.1f Ki=%.2f Kd=%.3f cost=%s%s -> %s (best so far %.1f)",
        evalCount_, MAX_EVALS, paramIdx_, twiddleStage_ == 0 ? "+" : "-",
        currentGains_.kp, currentGains_.ki, currentGains_.kd,
        costTxt, avgNote, improved ? "ACCEPTED, new best" : "rejected, best kept",
        bestCost_));

    nextTwiddleStep(improved);
}

void PidAutoTuner::nextTwiddleStep(bool improved)
{
    // Twiddle (pBase_ = parametrenin bozulmadan önceki değeri):
    //   stage 0: pBase+dp denendi.  iyi -> dp*=1.1, sonraki parametre.
    //                               kötü -> pBase-dp dene (stage 1).
    //   stage 1: pBase-dp denendi.  iyi -> dp*=1.1, sonraki parametre.
    //                               kötü -> pBase'e dön, dp küçült.
    // Bir aday robotu devirdiyse adım 0.9 yerine 0.5 ile küçültülür.
    bool advanceParam = true;
    const int i = paramIdx_;

    if (improved) {
        dp_[i] *= 1.1f;                    // p_[i] yeni en iyi değerde kalır
    } else {
        bool tryMinus = false;
        if (twiddleStage_ == 0) {
            const float minusVal = clampGain(i, pBase_ - dp_[i]);
            // Eksi tarafta anlamlı bir yer varsa onu dene.
            if (pBase_ - minusVal > 0.25f * dp_[i]) {
                p_[i] = minusVal;
                twiddleStage_ = 1;
                advanceParam = false;
                tryMinus = true;
            }
        }
        if (!tryMinus) {
            p_[i] = pBase_;                // geri al
            dp_[i] *= roundFailed_ ? 0.5f : 0.9f;
        }
    }

    // Convergence / caps - checked before launching the next candidate.
    float sumDp = dp_[0] / std::max(p_[0], 1e-3f)
                + dp_[1] / std::max(p_[1], 1e-3f)
                + dp_[2] / std::max(p_[2], 1e-3f);
    if (advanceParam && sumDp < 3.0f * CONVERGE_FRAC) {
        finish("converged");
        return;
    }
    if (evalCount_ >= MAX_EVALS) {
        finish("max evals");
        return;
    }

    if (advanceParam) {
        // Artı yönde yer kalan ilk parametreye geç (sınıra dayananı atla).
        for (int k = 0; k < 3; ++k) {
            paramIdx_ = (paramIdx_ + 1) % 3;
            pBase_ = p_[paramIdx_];
            const float plusVal = clampGain(paramIdx_, pBase_ + dp_[paramIdx_]);
            twiddleStage_ = 0;
            roundFailed_ = false;
            if (plusVal - pBase_ > 0.25f * dp_[paramIdx_]) {
                p_[paramIdx_] = plusVal;
                break;
            }
            const float minusVal = clampGain(paramIdx_, pBase_ - dp_[paramIdx_]);
            if (pBase_ - minusVal > 0.25f * dp_[paramIdx_]) {
                p_[paramIdx_] = minusVal;
                twiddleStage_ = 1;
                break;
            }
            dp_[paramIdx_] *= 0.5f;        // iki yön de kapalı: adımı küçült, sıradakine bak
            if (k == 2) { finish("converged"); return; }
        }
    }
    applyParamVector();
    startCandidate(currentGains_);
}

// ---------------------------------------------------------------------------
// Per-loop entry point (control thread, 200 Hz)
// ---------------------------------------------------------------------------

bool PidAutoTuner::feedSample(float angleErrDeg, float gyroRateDps,
                              int pwmAbs, bool userCmdActive)
{
    if (!active_.load()) return false;

    // Deferred begin — runs in the control thread so all state is owned here.
    if (beginRequest_.exchange(false)) {
        originalGains_ = beginGains_;
        bestGains_     = beginGains_;
        bestCost_      = 1e12f;
        baselineDone_  = false;
        evalCount_     = 0;
        fallCount_     = 0;
        // Parameter vector [kp, kd, ki] and initial search deltas.
        p_[0] = beginGains_.kp;
        p_[1] = beginGains_.kd;
        p_[2] = beginGains_.ki;
        // 20 adımlık kısa arama: adımlar küçük tutulur. Kd'yi bir kerede
        // %30 artırmak (0.95 -> 1.23) robotu her seferinde deviriyordu.
        dp_[0] = std::max(0.10f * p_[0], 1.0f);     // Kp: ±10 %
        dp_[1] = std::max(0.15f * p_[1], 0.05f);    // Kd: ±15 % (en az 0.05)
        dp_[2] = std::max(0.20f * p_[2], 0.05f);    // Ki: ±20 %
        for (int k = 0; k < 3; ++k) {
            // Başlangıç sınır dışındaysa önce içeri çek, sonra ±%15 pencere aç.
            p_[k]  = std::clamp(p_[k], GMIN[k], GMAX[k]);
            hi_[k] = std::min(GMAX[k], p_[k] * (1.0f + RUN_TRAVEL));
            lo_[k] = std::min(std::max(GMIN[k], p_[k] * (1.0f - RUN_TRAVEL)), hi_[k]);
            failHi_[k] = 0.0f; failLo_[k] = 0.0f;
        }
        baseHalf_ = false;
        confirming_ = false;
        pBase_ = p_[0];
        roundFailed_ = false;
        calmCount_ = 0;
        applyParamVector();
        startCandidate(currentGains_);
    }

    // User asked to stop from the app.
    if (stopRequest_.load()) {
        finish("stopped by user");
        return true;
    }

    // Düşme: aday elenir ama öğrenme BİTMEZ. Toparlanma fazına geçilir;
    // robot kaldırılıp en iyi kazançlarla sakin durunca sıradaki adaya
    // devam edilir (maliyet = sonsuz, evalDone Recover sonunda çağrılır).
    if (fallFlag_.exchange(false)) {
        motionSpeedCmd_ = 0;
        motionTurnCmd_  = 0;
        disturbanceDeg_ = 0.0f;
        fallCount_++;
        pushStatus(QString::asprintf("FALL during eval (%d) - stand the robot up to continue",
                                     fallCount_));
        candidateFailed_ = true;
        phase_ = Phase::Recover;
        loopCount_ = 0;
        calmCount_ = 0;
        return false;
    }

    // Joystick touched mid-evaluation → measurements are contaminated.
    // Restart the current candidate from the settle phase.
    if (userCmdActive) {
        if (phase_ == Phase::Measure || loopCount_ > 0) {
            startCandidate(currentGains_);
        }
        return false;
    }

    // Erken kurtarma: aday robotu devirmek üzere. Düşmeyi beklemeden adayı
    // ele, manevrayı kes ve en iyi kazançlarla toparlan (gains() Recover
    // fazında bestGains_ döndürür). Baseline ölçümünde uygulanmaz - orada
    // dönülecek daha iyi bir set yok.
    if (baselineDone_ &&
        (phase_ == Phase::Settle || phase_ == Phase::Measure) &&
        (std::fabs(angleErrDeg) > BAIL_ERR_DEG ||
         std::fabs(gyroRateDps) > BAIL_RATE_DPS)) {
        motionSpeedCmd_ = 0;
        motionTurnCmd_  = 0;
        disturbanceDeg_ = 0.0f;
        candidateFailed_ = true;
        phase_ = Phase::Recover;
        loopCount_ = 0;
        calmCount_ = 0;
        pushStatus(QString::asprintf(
            "candidate bailed out (err %.1f deg, rate %.0f) Kp=%.1f Ki=%.2f Kd=%.3f",
            angleErrDeg, gyroRateDps, currentGains_.kp, currentGains_.ki, currentGains_.kd));
        return false;
    }

    switch (phase_) {
    case Phase::Idle:
        return false;

    case Phase::Recover:
        loopCount_++;
        if (std::fabs(angleErrDeg) < CALM_ERR_DEG && std::fabs(gyroRateDps) < CALM_RATE_DPS)
            calmCount_++;
        else
            calmCount_ = 0;
        if ((loopCount_ >= RECOVER_LOOPS && calmCount_ >= CALM_LOOPS) ||
            loopCount_ >= RECOVER_TIMEOUT) {
            if (!baselineDone_) {
                startCandidate(currentGains_);      // baseline ölçümünü yeniden başlat
                return false;
            }
            evalDone(std::numeric_limits<float>::infinity());
            return !active_.load();
        }
        return false;

    case Phase::Settle:
        loopCount_++;
        if (loopCount_ >= SETTLE_LOOPS) {
            phase_ = Phase::Measure;
            loopCount_ = 0;
        }
        return false;

    case Phase::Measure: {
        loopCount_++;

        // GERCEK manevra senaryosu: sanal egim darbesi yerine her aday,
        // kullanicinin yasadigi durumun aynisiyla sinanir - ileri sur/kes
        // (fren asimi), geri sur/kes ve iki yone donus. Komut kesildigi
        // andaki toparlanma da olcum penceresinin icinde kalir; maliyet
        // fonksiyonu boylece "dur deyince en kisa surede dengeye gel"
        // davranisini odullendirir.
        disturbanceDeg_ = 0.0f;
        motionSpeedCmd_ = 0;
        motionTurnCmd_  = 0;
        if      (loopCount_ >= FWD_START   && loopCount_ < FWD_END)   motionSpeedCmd_ = +moveCmd_;
        else if (loopCount_ >= BACK_START  && loopCount_ < BACK_END)  motionSpeedCmd_ = -moveCmd_;
        else if (loopCount_ >= LEFT_START  && loopCount_ < LEFT_END)  motionTurnCmd_  = +turnCmd_;
        else if (loopCount_ >= RIGHT_START && loopCount_ < RIGHT_END) motionTurnCmd_  = -turnCmd_;

        sumErrSq_  += (double)angleErrDeg * (double)angleErrDeg;
        sumRateSq_ += (double)gyroRateDps * (double)gyroRateDps;
        sumPwmSq_  += (double)pwmAbs * (double)pwmAbs;
        nSamples_++;

        if (loopCount_ >= MEASURE_LOOPS) {
            disturbanceDeg_ = 0.0f;
            motionSpeedCmd_ = 0;
            motionTurnCmd_  = 0;
            // Cost weighting:
            //   err²  : tracking accuracy         (deg²,   ~0.1..4)   ×100
            //   rate² : oscillation / jitter      (dps²,   ~50..2000) ×0.05
            //   pwm²  : control effort / chatter  (pwm²,   ~100..8000)×0.002
            float meanErr  = (float)(sumErrSq_  / std::max(nSamples_, 1));
            float meanRate = (float)(sumRateSq_ / std::max(nSamples_, 1));
            float meanPwm  = (float)(sumPwmSq_  / std::max(nSamples_, 1));
            float cost = 100.0f * meanErr + 0.05f * meanRate + 0.002f * meanPwm;
            evalDone(cost);
            return !active_.load();
        }
        return false;
    }
    }
    return false;
}
