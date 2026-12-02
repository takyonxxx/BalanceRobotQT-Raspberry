#ifndef PIDADAPTER_H
#define PIDADAPTER_H

// -----------------------------------------------------------------------------
// PidAdapter — düğmesiz, arka planda SÜREKLİ çalışan pitch-PID ince ayarı.
//
// PidAutoTuner'dan farkı: manevra enjekte etmez, robotu bilerek sallamaz.
// Yalnızca robot komutsuz ve sakin dururken çalışır ve çok küçük adımlar
// (%2-8) dener:
//
//   - Her deneme 6 pencereden oluşur: MEVCUT, ADAY, MEVCUT, ADAY, MEVCUT, ADAY
//     (her biri ~1.2 s yerleşme + ~4.8 s ölçüm). Mevcut ve aday art arda
//     ölçüldüğü için zemin/pil gibi yavaş değişen koşullar iki tarafa eşit
//     yansır.
//   - Aday ancak 3 çiftin hepsinde daha iyiyse (veya 2'sinde iyi ve ortalamada
//     %10'dan fazla iyiyse) kabul edilir. Tek bir şanslı ölçüm yetmez.
//   - Aday ölçülürken salınım büyürse (açı hatası / dönme hızı eşiği) aday
//     anında bırakılır ve mevcut kazançlara dönülür.
//   - Kazançlar "çapa"dan (son tam PID öğrenme sonucu ya da elle girilen
//     değer) en fazla ±%25 uzaklaşabilir; böylece yalnızca duruşa bakarak
//     sürüşü bozacak kadar kayamaz.
//   - Kullanıcı komut verdiği anda deneme askıya alınır ve MEVCUT kazançlar
//     kullanılır: sürüş hiçbir zaman denenmemiş kazançla yapılmaz.
//
// Tüm fonksiyonlar yalnızca kontrol döngüsü thread'inden çağrılır.
// -----------------------------------------------------------------------------
class PidAdapter
{
public:
    struct Gains { float kp, ki, kd; };   // ki GERÇEK ölçekte

    /// Mevcut kazançları ve çapayı ayarla, süren denemeyi iptal et.
    void reset(const Gains &base, const Gains &anchor);

    /// Her döngüde (armed iken) çağrılır. eligible = robot komutsuz ve sakin.
    /// true dönerse base() DEĞİŞTİ (aday kabul edildi) - çağıran kaydeder.
    bool step(bool eligible, float errDeg, float rateDps, int pwmAbs);

    /// Bu döngüde uygulanacak kazançlar.
    Gains gains() const { return useCand_ ? cand_ : base_; }
    Gains base()  const { return base_; }

private:
    static constexpr int   SETTLE_LOOPS   = 200;
    static constexpr int   MEASURE_LOOPS  = 800;
    static constexpr int   COOLDOWN_LOOPS = 500;
    static constexpr int   PAIRS          = 3;
    static constexpr float BAIL_ERR_DEG   = 4.0f;
    static constexpr float BAIL_RATE_DPS  = 150.0f;
    static constexpr float STEP_INIT      = 0.05f;
    static constexpr float STEP_MIN       = 0.02f;
    static constexpr float STEP_MAX       = 0.08f;
    static constexpr float BAND           = 0.25f;   // çapadan en fazla ±%25

    float &field(Gains &g, int idx) const;
    bool  makeCandidate();
    void  finishTrial(bool accepted, const char *why);
    void  restartWindow();

    Gains base_{0, 0, 0};
    Gains anchor_{0, 0, 0};
    Gains cand_{0, 0, 0};
    bool  haveCand_{false};
    bool  useCand_{false};

    int   param_{0};                 // 0=kp 1=kd 2=ki
    float step_[3] = {STEP_INIT, STEP_INIT, STEP_INIT};
    int   dir_[3]  = {+1, +1, +1};
    bool  triedOther_[3] = {false, false, false};

    int    window_{0};               // 0..2*PAIRS-1; çift=mevcut, tek=aday
    int    loop_{0};
    int    cooldown_{0};
    double sumErr_{0}, sumRate_{0}, sumPwm_{0};
    float  cost_[2 * PAIRS] = {0};
};

#endif // PIDADAPTER_H
