// ztphone: необязательный модуль телефона. Пишет видео с камеры телефона в MP4 (H.264 + AAC).
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdint.h>
#include <string>
#include <vector>
#include <deque>

struct Lock { // короткие участки между потоками
	SRWLOCK& l;
	explicit Lock(SRWLOCK& x) : l(x) { AcquireSRWLockExclusive(&l); }
	~Lock() { ReleaseSRWLockExclusive(&l); }
	Lock(const Lock&) = delete;
};
int64_t Now100();                       // время в сотнях наносекунд, те же часы, что у WASAPI
std::string Err(const char* what, long hr);

// --- звук ---
constexpr int RATE = 48000;
struct AudioTrack { // один источник: игра или микрофон
	SRWLOCK lock = SRWLOCK_INIT;
	std::vector<float> buf;             // стерео
	int64_t start = 0;                  // номер первого отсчёта в buf от начала записи
	int64_t t0 = 0;
	volatile LONG stop = 0;
	volatile LONG state = 0;            // 0 запускается, 1 пишет, -1 не получилось
	volatile LONG talk = 1;             // затвор микрофона: 1 пишем, 0 в файл уходит тишина. Звук игры всегда открыт
	float gate = 1.f;                   // где сейчас плавный затвор, трогаем только под lock
	char err[160] = {};
	bool mic = false;
	HANDLE th = nullptr;
	void Begin(bool isMic, int64_t begin);
	void End();
	void Append(const float* s, size_t frames, int64_t qpc);
	void Mix(int64_t at, size_t frames, float gain, float* out); // прибавляет и забывает всё, что раньше
};

// --- кадры ---
struct Frame { double t = 0; int pitch = 0; bool rgba = false; std::vector<uint8_t> px; };
struct Mark { uint8_t token; double t; bool last; };
bool HookInit(std::string& err);        // один раз, из главного потока
bool CaptureStart(int w, int h, std::string& err);
uint8_t CaptureMark(double t, bool last);
bool CapturePop(Frame& f);              // забрать готовый кадр
void CaptureRecycle(Frame& f);
bool CaptureDone();
void CaptureStop();
void CaptureStats(int& marks, int& got, int& dropped, std::string& err);
constexpr int MARK_RB = 91;             // красный и синий у метки, зелёный - её номер

// --- запись ---
struct RecParams { std::wstring path; int w, h, fps, kbps; float game, mic; bool hw; int maxSec; };
struct RecStatus { std::string state, err, game, mic, enc, file; int frames = 0, dropped = 0; double secs = 0, size = 0; };
bool RecStart(const RecParams& p, std::string& err);
bool RecActive();
uint8_t RecMark(bool last);
void RecAbort();                        // меток больше не будет: сохранить, что есть
void RecTalk(bool on);                  // говорит ли игрок в голосовой чат: пока нет, микрофон пишет тишину
RecStatus RecGet();
bool RecWait(DWORD ms);
void ToNV12(const uint8_t* src, int pitch, bool rgba, int w, int h, uint8_t* y, uint8_t* uv);
