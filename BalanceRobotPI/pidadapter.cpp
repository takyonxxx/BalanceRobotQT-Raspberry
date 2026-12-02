#include "pidadapter.h"
#include <QDebug>
#include <QString>
#include <algorithm>
#include <cmath>

namespace {
// [kp, kd, ki] mutlak sınırlar (PidAutoTuner ile aynı).
// Otomatik PID öğrenmeyle AYNI güvenli aralık (pidautotuner.h): bu robot
// Kp 53-58'de ve Kd 1.09 üstünde tekrar tekrar devrildi.
const float GMIN[3] = { 5.0f, 0.50f, 0.05f };
const float GMAX[3] = { 52.0f, 1.00f, 1.50f };
const char *PNAME[3] = { "Kp", "Kd", "Ki" };
}

float &PidAdapter::field(Gains &g, int idx) const
{
    return idx == 0 ? g.kp : (idx == 1 ? g.kd : g.ki);
}

void PidAdapter::reset(const Gains &base, const Gains &anchor)
{
    base_ = base;
    anchor_ = anchor;
    // Mevcut kazanç çapanın ±%25 bandının dışındaysa (ör. settings.ini elle
    // düzenlendi) çapa geçersizdir: mevcut değeri çapa yap. Aksi halde ilk
    // aday banda kırpılır ve kazanç bir anda çok uzağa sıçrardı.
    {
        Gains b = base_, a = anchor_;
        for (int i = 0; i < 3; ++i) {
            const float bv = field(b, i), av = field(a, i);
            if (av <= 0.0f || bv < av * (1.0f - BAND) || bv > av * (1.0f + BAND)) {
                anchor_ = base_;
                break;
            }
        }
    }
    haveCand_ = false;
    useCand_ = false;
    window_ = 0;
    cooldown_ = COOLDOWN_LOOPS;
    restartWindow();
}

void PidAdapter::restartWindow()
{
    loop_ = 0;
    sumErr_ = sumRate_ = sumPwm_ = 0.0;
}

// Sıradaki parametre için aday üret. Sınırlar yüzünden aday mevcutla aynı
// çıkarsa false döner (deneme yapılmaz).
bool PidAdapter::makeCandidate()
{
    cand_ = base_;
    Gains a = anchor_;
    const float cur = field(base_, param_);
    const float anc = field(a, param_);
    float v = cur * (1.0f + (float)dir_[param_] * step_[param_]);
    v = std::clamp(v, anc * (1.0f - BAND), anc * (1.0f + BAND));
    v = std::clamp(v, GMIN[param_], GMAX[param_]);
    if (std::fabs(v - cur) < 0.005f * std::max(cur, 1e-3f)) return false;
    field(cand_, param_) = v;
    haveCand_ = true;
    return true;
}

void PidAdapter::finishTrial(bool accepted, const char *why)
{
    const int p = param_;
    if (accepted) {
        qDebug().noquote() << QString::asprintf(
            "[ADAPT] accepted %s %.3f -> %.3f (%s)  now Kp=%.1f Ki=%.2f Kd=%.3f",
            PNAME[p], field(base_, p), field(cand_, p), why,
            cand_.kp, cand_.ki, cand_.kd);
        base_ = cand_;
        step_[p] = std::min(step_[p] * 1.2f, STEP_MAX);
        triedOther_[p] = false;
        param_ = (param_ + 1) % 3;
    } else {
        if (haveCand_)
            qDebug().noquote() << QString::asprintf(
                "[ADAPT] rejected %s %.3f -> %.3f (%s)",
                PNAME[p], field(base_, p), field(cand_, p), why);
        if (!triedOther_[p]) {
            dir_[p] = -dir_[p];          // önce diğer yönü dene
            triedOther_[p] = true;
        } else {
            step_[p] = std::max(step_[p] * 0.7f, STEP_MIN);
            triedOther_[p] = false;
            param_ = (param_ + 1) % 3;
        }
    }
    haveCand_ = false;
    useCand_ = false;
    window_ = 0;
    restartWindow();
}

bool PidAdapter::step(bool eligible, float errDeg, float rateDps, int pwmAbs)
{
    // Komut var / robot sakin değil: mevcut kazançlara dön, pencereyi baştan al.
    if (!eligible) {
        useCand_ = false;
        restartWindow();
        return false;
    }
    if (cooldown_ > 0) {
        cooldown_--;
        useCand_ = false;
        return false;
    }

    // Yeni deneme: aday üret.
    if (!haveCand_) {
        if (!makeCandidate()) {
            finishTrial(false, "at limit");
            return false;
        }
        window_ = 0;
        restartWindow();
    }

    const bool candWindow = (window_ % 2) == 1;
    useCand_ = candWindow;

    // Güvenlik: salınım büyüyor.
    if (std::fabs(errDeg) > BAIL_ERR_DEG || std::fabs(rateDps) > BAIL_RATE_DPS) {
        if (candWindow) {
            finishTrial(false, "bailed out");
        } else {
            // Mevcut kazançlarla sarsıldı (itme vb.) - ölçümü çöpe at.
            useCand_ = false;
            restartWindow();
        }
        cooldown_ = COOLDOWN_LOOPS;
        return false;
    }

    loop_++;
    if (loop_ <= SETTLE_LOOPS) return false;

    sumErr_  += (double)errDeg * errDeg;
    sumRate_ += (double)rateDps * rateDps;
    sumPwm_  += (double)pwmAbs * pwmAbs;

    if (loop_ < SETTLE_LOOPS + MEASURE_LOOPS) return false;

    // Pencere bitti - PidAutoTuner ile aynı maliyet ağırlıkları.
    const double n = MEASURE_LOOPS;
    cost_[window_] = (float)(100.0 * sumErr_ / n + 0.05 * sumRate_ / n
                             + 0.002 * sumPwm_ / n);
    window_++;
    restartWindow();
    if (window_ < 2 * PAIRS) return false;

    // Karar: eşleştirilmiş karşılaştırma.
    int wins = 0;
    float sumB = 0.0f, sumC = 0.0f;
    for (int i = 0; i < PAIRS; ++i) {
        const float b = cost_[2 * i], c = cost_[2 * i + 1];
        sumB += b; sumC += c;
        if (c < b) wins++;
    }
    const bool accepted = (wins == PAIRS && sumC < 0.97f * sumB) ||
                          (wins >= PAIRS - 1 && sumC < 0.90f * sumB);
    const QString why = QString::asprintf("cost %.1f vs %.1f, %d/%d",
                                          sumC / PAIRS, sumB / PAIRS, wins, PAIRS);
    finishTrial(accepted, why.toLocal8Bit().constData());
    return accepted;
}
