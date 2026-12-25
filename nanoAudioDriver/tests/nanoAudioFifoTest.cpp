// ============================================================================
// nanoAudioFifoTest.cpp
// Teste automático do FIFO de captura (nanoAudioCaptureFifo.h). Não precisa de placa de som.
//
// Simula o loop de áudio do driver com os relógios, os pacotes e a carga da DAW escolhidos e
// confere o que se ouviria: falta de áudio, estalo ou latência alta.
//
// O caso delicado é entrada e saída com relógios diferentes: de tempos em tempos, um pacote inteiro
// passa a chegar depois da leitura em vez de antes. Quem segura esse degrau é a espera de até 4 ms
// que o driver faz pelo pacote atrasado (processBlock), por isso ela também é simulada aqui.
//
// Roda em Compilar_e_Gerar_Instalador.bat e no CTest, em poucos segundos. Sai com 1 se falhar.
// ============================================================================

#include "nanoAudioCaptureFifo.h"

#include <atomic>
#include <cstdio>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr double kOutRate = 48000.0;
constexpr double kPi      = 3.14159265358979323846;

struct Scenario {
    const char* name;
    double minutes;
    long   block;
    double driftPpm;            // quanto a entrada anda mais rápido que a saída
    double inRate     = 48000.0;
    double packetMs   = 10.0;   // intervalo entre pacotes da entrada
    double burstMs    = 10.0;   // intervalo entre consumos da saída
    double jitterMs   = 1.0;    // maior atraso aleatório de um pacote
    double dawLoad    = 0.2;    // tempo médio de cálculo da DAW, em fração do bloco
    double dawStallMs = 0.0;    // travada única da DAW aos 60 s
    double inputGapMs = 0.0;    // a entrada para de chegar aos 60 s, por este tempo
    bool   exclusive  = false;  // o loop confere a fila a cada 1 ms em vez de esperar o mixer
    bool   sameCard   = false;  // mesmo relógio: a saída tem que ser cópia exata da entrada
};

struct Result {
    uint64_t faults     = 0;       // faltas de áudio na execução inteira
    uint64_t outFaults  = 0;       // vezes em que a fila de saída esvaziou
    // Em regime: depois da partida e, quando há um tropeço proposital, depois de se recuperar dele
    uint64_t lateFaults = 0;
    uint64_t lateSkips  = 0;
    double   minLatency = 1e9;     // ms
    double   maxLatency = 0.0;
    double   margin     = 0.0;     // ms, no fim
    float    worstClick = 0.0f;    // desvio em relação a um tom contínuo
    bool     exactCopy  = true;

    float    worstJump  = 0.0f;    // o mesmo desvio na execução inteira (partida, falta, descarte)
};

// Sinal de entrada, periódico: um tom de 1 kHz (para achar estalos) ou ruído (para conferir a cópia).
std::vector<float> MakeSignal(const Scenario& s) {
    if (s.sameCard) {
        std::mt19937 rng(7);
        std::uniform_real_distribution<float> noise(-0.5f, 0.5f);
        std::vector<float> v(1 << 16);
        for (float& x : v) x = noise(rng);
        return v;
    }
    std::vector<float> v(static_cast<size_t>(std::lround(s.inRate / 100.0)));   // 10 ms = 10 ciclos
    for (size_t i = 0; i < v.size(); ++i) v[i] = static_cast<float>(0.5 * std::sin(2.0 * kPi * 1000.0 * i / s.inRate));
    return v;
}

Result Run(const Scenario& s, unsigned seed) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> uniform(0.0, 1.0);

    const double trueInRate = s.inRate * (1.0 + s.driftPpm * 1e-6);
    const long   packet     = std::lround(s.inRate * s.packetMs / 1000.0);
    const long   burst      = std::lround(kOutRate * s.burstMs / 1000.0);
    const double end        = s.minutes * 60.0;
    const double settled    = (s.dawStallMs > 0.0 || s.inputGapMs > 0.0) ? 90.0 : 30.0;

    CaptureFifo fifo;
    fifo.Configure(1, s.inRate, kOutRate, s.block, burst, std::lround(kOutRate * 0.010), 0);

    // ---- Entrada: pacotes no relógio dela ----
    const std::vector<float> signal = MakeSignal(s);
    size_t       signalPos = 0;
    uint64_t     received = 0, packets = 0;
    const double packetTime  = packet / trueInRate;
    // Na mesma placa o encaixe entre pacote e leitura é fixo (em uma Realtek, 3 ms antes dela)
    const double firstPacket = s.sameCard ? 0.007 : uniform(rng) * packetTime;
    double       arrival     = firstPacket;
    double       t           = 0.0;

    auto drain = [&]() {
        while (arrival <= t) {
            fifo.PrepareWrite(static_cast<size_t>(packet));
            float* dst = fifo.WritePtr(0);
            for (long i = 0; i < packet; ++i) {
                dst[i] = signal[signalPos];
                if (++signalPos == signal.size()) signalPos = 0;
            }
            fifo.CommitWrite(static_cast<size_t>(packet));
            received += static_cast<uint64_t>(packet);
            const double nominal = firstPacket + static_cast<double>(++packets) * packetTime;
            arrival = std::max(arrival, nominal + uniform(rng) * s.jitterMs / 1000.0);
            const double gapEnd = 60.0 + s.inputGapMs / 1000.0;
            if (nominal > 60.0 && nominal < gapEnd) arrival = gapEnd;
        }
    };

    // ---- Saída: fila que o mixer (ou a placa) consome aos saltos ----
    Result r;
    const long target    = burst + (s.exclusive ? s.block * 2 + 96 : std::max(s.block * 2, 240L));
    long       queue     = target;
    double     nextBurst = burst / kOutRate;
    auto consume = [&]() {
        for (; nextBurst <= t; nextBurst += burst / kOutRate) {
            if (queue < burst) ++r.outFaults;
            queue = std::max(0L, queue - burst);
        }
    };

    std::vector<float> out(static_cast<size_t>(s.block));
    float* const channels[1] = { out.data() };
    const float  tone = static_cast<float>(2.0 * std::cos(2.0 * kPi * 1000.0 / kOutRate));
    float    prev1 = 0.0f, prev2 = 0.0f;
    size_t   copyPos = SIZE_MAX;
    uint64_t faultsBefore = 0, skipsBefore = 0;
    double   secondMin = 1e9, secondEnd = 0.0;
    bool     measuring = false, stalled = false;

    while (t < end) {
        t = s.exclusive ? t + 0.001 : std::max(t, nextBurst);
        consume();
        drain();
        while (queue + s.block <= target) {
            // Como no driver: com o pacote atrasado, espera até 4 ms (ou metade da fila de saída)
            const double deadline = t + std::min(0.004, queue * 0.5 / kOutRate);
            while (fifo.Starving() && t < deadline) {
                t += 0.001;
                consume();
                drain();
            }
            const bool ok     = fifo.ReadBlock(channels);
            const bool steady = t > settled;

            if (!s.sameCard) {
                for (float x : out) {   // em um tom contínuo, x[n+1] + x[n-1] = 2cos(w)·x[n]
                    const float error = std::fabs(x + prev2 - tone * prev1);
                    r.worstJump = std::max(r.worstJump, error);
                    if (steady) r.worstClick = std::max(r.worstClick, error);
                    prev2 = prev1;
                    prev1 = x;
                }
            }
            if (steady) {
                if (!measuring) {
                    measuring    = true;
                    faultsBefore = fifo.Underruns();
                    skipsBefore  = fifo.SkippedFrames();
                    secondEnd    = t + 1.0;
                }
                // Idade da próxima amostra a entregar; vale a menor de cada segundo (a última leitura da rajada)
                const double captured = (t - firstPacket) * trueInRate + packet;
                secondMin = std::min(secondMin, (captured - static_cast<double>(received) + fifo.PendingFrames()) * 1000.0 / s.inRate);
                if (t >= secondEnd) {
                    r.minLatency = std::min(r.minLatency, secondMin);
                    r.maxLatency = std::max(r.maxLatency, secondMin);
                    secondMin    = 1e9;
                    secondEnd    = t + 1.0;
                }
                if (s.sameCard) {
                    for (size_t p = 0; copyPos == SIZE_MAX && p < signal.size(); ++p) {
                        if (signal[p] == out[0] && signal[(p + 1) % signal.size()] == out[1]) copyPos = p;
                    }
                    for (long i = 0; i < s.block && r.exactCopy; ++i) {
                        r.exactCopy = ok && copyPos != SIZE_MAX && out[i] == signal[copyPos];
                        copyPos     = (copyPos + 1) % signal.size();
                    }
                }
            }

            queue += s.block;
            t     += uniform(rng) * 2.0 * s.dawLoad * s.block / kOutRate;
            if (s.dawStallMs > 0.0 && !stalled && t > 60.0) {
                stalled = true;
                t += s.dawStallMs / 1000.0;
            }
            consume();
            drain();
        }
    }
    r.faults     = fifo.Underruns();
    r.lateFaults = r.faults - faultsBefore;
    r.lateSkips  = fifo.SkippedFrames() - skipsBefore;
    r.margin     = fifo.MarginFrames() * 1000.0 / kOutRate;
    return r;
}

// Devolve o motivo da reprovação ("" = aprovado).
std::string Check(const Scenario& s, const Result& r) {
    const double margin = s.inputGapMs > 0.0 ? 7.0 : 4.0;   // sobe 3 ms depois de uma falta
    // Um pacote, o maior atraso dele, a margem, o excesso que o controle tolera e 2 ms de sobra
    const double limit  = s.packetMs + s.jitterMs + margin + std::max(2.0, s.block * 1000.0 / kOutRate) + 2.0;
    std::string why;
    if (s.inputGapMs > 0.0 ? r.faults != 1 : r.faults != 0) why += " faltou áudio;";
    if (r.lateFaults > 0)                                   why += " faltou áudio em regime;";
    if (r.lateSkips > 0)                                    why += " descartou áudio em regime;";
    if (s.dawStallMs == 0.0 && r.outFaults > 0)             why += " a saída esvaziou;";
    if (std::fabs(r.margin - margin) > 0.1)                 why += " margem errada;";
    if (r.maxLatency > limit)                               why += " latência alta;";
    if (s.sameCard && !r.exactCopy)                         why += " a cópia não foi bit a bit;";
    if (r.worstClick > 1e-4f)                               why += " estalo em regime;";
    if (r.worstJump > 0.1f)                                 why += " estalo ao partir, faltar ou descartar;";
    return why;
}

std::vector<Scenario> Scenarios() {
    std::vector<Scenario> v;
    auto add = [&](const char* name, double minutes, long block, double ppm) -> Scenario& {
        Scenario s = {};
        s.name     = name;
        s.minutes  = minutes;
        s.block    = block;
        s.driftPpm = ppm;
        v.push_back(s);
        return v.back();
    };
    // Relógios diferentes. A duração dá tempo de os pacotes darem ao menos uma volta inteira em relação
    // às leituras. 200 ppm já é folgado: cristais comuns ficam abaixo de 100.
    add("entrada mais lenta, 50 ppm, bloco 64",     10,   64,  -50);
    add("entrada mais lenta, 200 ppm, bloco 32",     4,   32, -200);
    add("entrada mais lenta, 200 ppm, bloco 256",    4,  256, -200);
    add("entrada mais rápida, 50 ppm, bloco 64",    10,   64,   50);
    add("entrada mais rápida, 200 ppm, bloco 256",   4,  256,  200);
    add("DAW a 60%, bloco 32",                       6,   32, -100).dawLoad = 0.6;
    add("DAW a 50%, bloco 512",                      6,  512, -100).dawLoad = 0.5;
    add("DAW trava por 300 ms",                      5,  256, -100).dawStallMs = 300.0;
    add("entrada some por 200 ms",                   5,  256, -100).inputGapMs = 200.0;
    add("pacotes que atrasam até 8 ms",              6,  128, -100).jitterMs = 8.0;
    add("pacotes de 21 ms (mesa USB antiga)",        6,   64, -100).packetMs = 64.0 / 3.0;
    add("saída que consome 20 ms por vez",           6,   64, -100).burstMs = 20.0;
    add("entrada em 44,1 kHz",                       6,  128, -100).inRate = 44100.0;
    add("entrada em 96 kHz",                         5,   64,  100).inRate = 96000.0;

    Scenario& exclusive = add("modo exclusivo, pacotes de 3 ms", 4, 64, -100);
    exclusive.exclusive = true;
    exclusive.packetMs  = exclusive.burstMs = 3.0;
    exclusive.jitterMs  = 0.3;

    add("mesma placa, bloco 32",   2,   32, 0).sameCard = true;
    add("mesma placa, bloco 256",  2,  256, 0).sameCard = true;
    add("mesma placa, bloco 1024", 2, 1024, 0).sameCard = true;
    return v;
}

} // namespace

int main() {
    const std::vector<Scenario> scenarios = Scenarios();
    constexpr unsigned kSeeds = 4;   // encaixes e atrasos diferentes
    std::vector<Result> results(scenarios.size() * kSeeds);

    std::atomic<size_t>      next{0};
    std::vector<std::thread> workers;
    const unsigned           count = std::max(1u, std::thread::hardware_concurrency() / 2);
    for (unsigned i = 0; i < count; ++i) {
        workers.emplace_back([&]() {
            for (size_t k; (k = next++) < results.size();) results[k] = Run(scenarios[k / kSeeds], static_cast<unsigned>(k % kSeeds) + 1);
        });
    }
    for (std::thread& w : workers) w.join();

    int failures = 0;
    for (size_t i = 0; i < scenarios.size(); ++i) {
        std::string why;
        double lo = 1e9, hi = 0.0;
        for (unsigned k = 0; k < kSeeds; ++k) {
            const Result& r = results[i * kSeeds + k];
            if (why.empty()) why = Check(scenarios[i], r);
            lo = std::min(lo, r.minLatency);
            hi = std::max(hi, r.maxLatency);
        }
        if (!why.empty()) ++failures;
        std::printf("[%s] latência %4.1f a %4.1f ms | %s%s%s\n", why.empty() ? " ok " : "ERRO", lo, hi, scenarios[i].name,
                    why.empty() ? "" : " <-", why.c_str());
    }
    if (failures) std::printf("[ERRO] FIFO de captura: %d de %d cenários reprovados.\n", failures, static_cast<int>(scenarios.size()));
    else          std::printf("FIFO de captura: %d cenários aprovados.\n", static_cast<int>(scenarios.size()));
    return failures ? 1 : 0;
}
