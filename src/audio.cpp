// Звук. Игра: только сам Garry's Mod вместе с музыкой BASS (Windows 10 2004 и новее), другие программы не попадают.
// Микрофон: устройство записи по умолчанию.
#include "ztphone.h"
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <math.h>
#include <algorithm>

static const GUID IID_AC = { 0x1cb9ad4c, 0xdbfa, 0x4c32, { 0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2 } };
static const GUID IID_ACC = { 0xc8adbd64, 0xe71e, 0x48a0, { 0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17 } };
static const GUID CLSID_MMDE = { 0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e } };
static const GUID IID_MMDE = { 0xa95664d2, 0x9614, 0x4f35, { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 } };
static const GUID IID_AGILE = { 0x94ea2b94, 0xe9cc, 0x49e0, { 0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90 } };
static const GUID IID_DONE = { 0x41d949ab, 0x9862, 0x444a, { 0x80, 0xf6, 0xc2, 0x61, 0x33, 0x4d, 0xa5, 0xeb } };
static const GUID IID_UNK = { 0, 0, 0, { 0xc0, 0, 0, 0, 0, 0, 0, 0x46 } };

int64_t Now100()
{
	static LARGE_INTEGER f; if (!f.QuadPart) QueryPerformanceFrequency(&f);
	LARGE_INTEGER c; QueryPerformanceCounter(&c);
	return c.QuadPart / f.QuadPart * 10000000 + c.QuadPart % f.QuadPart * 10000000 / f.QuadPart;
}
std::string Err(const char* what, long hr) { char b[96]; snprintf(b, sizeof b, "%s: 0x%08lX", what, (unsigned long)hr); return b; }

// Параметры захвата одного процесса: в старых заголовках их нет
struct LoopParams { int type; DWORD pid; int mode; };

struct OnDone : IActivateAudioInterfaceCompletionHandler {
	volatile LONG refs = 1; HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	virtual ~OnDone() { CloseHandle(ev); }
	STDMETHODIMP QueryInterface(REFIID r, void** o) override
	{
		if (IsEqualGUID(r, IID_UNK) || IsEqualGUID(r, IID_DONE) || IsEqualGUID(r, IID_AGILE)) { *o = this; AddRef(); return S_OK; }
		*o = nullptr; return E_NOINTERFACE;
	}
	STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs); }
	STDMETHODIMP_(ULONG) Release() override { LONG n = InterlockedDecrement(&refs); if (!n) delete this; return n; }
	STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override { SetEvent(ev); return S_OK; }
};

static HRESULT OpenGame(IAudioClient** out)
{
	HMODULE m = LoadLibraryW(L"mmdevapi.dll");
	typedef HRESULT(WINAPI * Fn)(LPCWSTR, REFIID, PROPVARIANT*, IActivateAudioInterfaceCompletionHandler*, IActivateAudioInterfaceAsyncOperation**);
	Fn fn = m ? (Fn)GetProcAddress(m, "ActivateAudioInterfaceAsync") : nullptr;
	if (!fn) return E_NOTIMPL;
	LoopParams lp = { 1, GetCurrentProcessId(), 0 }; // 1 - захват процесса, 0 - вместе с дочерними
	PROPVARIANT pv; memset(&pv, 0, sizeof pv);
	pv.vt = VT_BLOB; pv.blob.cbSize = sizeof lp; pv.blob.pBlobData = (BYTE*)&lp;
	OnDone* h = new OnDone;
	IActivateAudioInterfaceAsyncOperation* op = nullptr;
	HRESULT hr = fn(L"VAD\\Process_Loopback", IID_AC, &pv, h, &op);
	if (SUCCEEDED(hr)) {
		if (WaitForSingleObject(h->ev, 4000) != WAIT_OBJECT_0) hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
		else {
			HRESULT r2 = E_FAIL; IUnknown* u = nullptr;
			hr = op->GetActivateResult(&r2, &u);
			if (SUCCEEDED(hr)) hr = r2;
			if (SUCCEEDED(hr) && u) hr = u->QueryInterface(IID_AC, (void**)out);
			if (u) u->Release();
		}
	}
	if (op) op->Release();
	h->Release();
	return hr;
}
static HRESULT OpenMic(IAudioClient** out)
{
	IMMDeviceEnumerator* e = nullptr; IMMDevice* d = nullptr;
	HRESULT hr = CoCreateInstance(CLSID_MMDE, nullptr, CLSCTX_ALL, IID_MMDE, (void**)&e);
	if (SUCCEEDED(hr)) hr = e->GetDefaultAudioEndpoint(eCapture, eCommunications, &d);
	if (SUCCEEDED(hr)) hr = d->Activate(IID_AC, CLSCTX_ALL, nullptr, (void**)out);
	if (d) d->Release();
	if (e) e->Release();
	return hr;
}
static std::string Why(bool mic, HRESULT hr)
{
	if (mic && hr == (HRESULT)0x80070490) return "микрофон не найден";
	if (mic && hr == E_ACCESSDENIED) return "Windows не разрешает микрофон";
	if (!mic && (hr == E_NOTIMPL || hr == (HRESULT)0x80070002 || hr == E_INVALIDARG)) return "нужна Windows 10 2004 или новее";
	return Err(mic ? "микрофон" : "звук игры", hr);
}

static void Capture(AudioTrack* t)
{
	IAudioClient* c = nullptr; IAudioCaptureClient* cap = nullptr;
	HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	bool isFloat = false;
	HRESULT hr = E_FAIL;
	for (int tr = 0; tr < 2; tr++) { // сначала 16 бит, потом float
		if (c) { c->Release(); c = nullptr; }
		hr = t->mic ? OpenMic(&c) : OpenGame(&c);
		if (FAILED(hr) || !c) break;
		isFloat = tr == 1;
		WAVEFORMATEX f = {};
		f.wFormatTag = isFloat ? 3 : 1; f.nChannels = 2; f.nSamplesPerSec = RATE; f.wBitsPerSample = isFloat ? 32 : 16;
		f.nBlockAlign = f.nChannels * f.wBitsPerSample / 8; f.nAvgBytesPerSec = f.nBlockAlign * RATE;
		// микрофон Windows сама приводит к нашему формату
		DWORD fl = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | (t->mic ? 0x80000000 | 0x08000000 : AUDCLNT_STREAMFLAGS_LOOPBACK);
		hr = c->Initialize(AUDCLNT_SHAREMODE_SHARED, fl, 2000000, 0, &f, nullptr);
		if (SUCCEEDED(hr)) break;
	}
	if (SUCCEEDED(hr) && c) hr = c->SetEventHandle(ev);
	if (SUCCEEDED(hr) && c) hr = c->GetService(IID_ACC, (void**)&cap);
	if (SUCCEEDED(hr) && c) hr = c->Start();
	if (FAILED(hr) || !cap) {
		std::string w = Why(t->mic, hr);
		snprintf(t->err, sizeof t->err, "%s", w.c_str());
		InterlockedExchange(&t->state, -1);
	} else {
		InterlockedExchange(&t->state, 1);
		std::vector<float> tmp;
		while (!t->stop) {
			WaitForSingleObject(ev, 20);
			UINT32 n = 0;
			while (SUCCEEDED(hr = cap->GetNextPacketSize(&n)) && n) {
				BYTE* d = nullptr; UINT32 fr = 0; DWORD fl = 0; UINT64 pos = 0, qpc = 0;
				hr = cap->GetBuffer(&d, &fr, &fl, &pos, &qpc);
				if (hr != S_OK) break;
				tmp.assign((size_t)fr * 2, 0.f);
				if (d && !(fl & AUDCLNT_BUFFERFLAGS_SILENT)) {
					if (isFloat) memcpy(tmp.data(), d, tmp.size() * 4);
					else for (size_t i = 0; i < tmp.size(); i++) tmp[i] = ((const int16_t*)d)[i] / 32768.f;
				}
				int64_t now = Now100(), at = (int64_t)qpc;
				if ((fl & 4) || !qpc || at > now + 1000000 || at < now - 20000000) at = now - (int64_t)fr * 10000000 / RATE; // времени от драйвера верить нельзя
				t->Append(tmp.data(), fr, at);
				cap->ReleaseBuffer(fr);
			}
			if (FAILED(hr)) { snprintf(t->err, sizeof t->err, "%s", t->mic ? "микрофон отключили" : "звук игры пропал"); InterlockedExchange(&t->state, -1); break; }
		}
		c->Stop();
	}
	if (cap) cap->Release();
	if (c) c->Release();
	CloseHandle(ev);
}
static DWORD WINAPI Thread(void* p)
{
	HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	Capture((AudioTrack*)p);
	if (SUCCEEDED(co)) CoUninitialize();
	return 0;
}

void AudioTrack::Begin(bool isMic, int64_t begin)
{
	mic = isMic; t0 = begin; stop = 0; state = 0; err[0] = 0; buf.clear(); start = 0;
	InterlockedExchange(&talk, 1); gate = 1.f; // пока Lua не сказал иначе, микрофон пишется как раньше
	th = CreateThread(nullptr, 0, Thread, this, 0, nullptr);
}
void AudioTrack::End()
{
	InterlockedExchange(&stop, 1);
	if (th) { WaitForSingleObject(th, 6000); CloseHandle(th); th = nullptr; }
}
void AudioTrack::Append(const float* s, size_t frames, int64_t qpc)
{
	Lock l(lock);
	int64_t at = (qpc - t0) * RATE / 10000000, end = start + (int64_t)buf.size() / 2;
	if (at + (int64_t)frames <= 0) return;
	if (at < 0) { s += -at * 2; frames -= (size_t)-at; at = 0; }
	if (at > end + RATE / 20) { // была тишина: пакеты не приходили
		if (buf.empty()) start = at; else buf.resize(buf.size() + (size_t)std::min<int64_t>(at - end, RATE * 20) * 2, 0.f);
	} else if (at < end - RATE / 10) return; // часы устройства убежали вперёд: лишнее пропускаем
	buf.insert(buf.end(), s, s + frames * 2);
}
void AudioTrack::Mix(int64_t at, size_t frames, float gain, float* out)
{
	Lock l(lock);
	int64_t end = start + (int64_t)buf.size() / 2;
	// Затвор есть только у микрофона: пока игрок не говорит в голосовой чат, в файл идёт тишина, а не комната.
	// Отрезок буфера забываем в любом случае, иначе звук микрофона отстанет от картинки и от звука игры
	const float want = (!mic || talk) ? 1.f : 0.f, step = 1.f / 288; // около 6 мс: затвор не щёлкает
	float g = mic ? gate : 1.f;
	for (size_t i = 0; i < frames; i++) {
		if (mic) { if (g < want) g = std::min(want, g + step); else if (g > want) g = std::max(want, g - step); }
		int64_t p = at + (int64_t)i;
		if (p < start || p >= end) continue;
		const float k = gain * (mic ? g : 1.f);
		out[i * 2] += buf[(size_t)(p - start) * 2] * k;
		out[i * 2 + 1] += buf[(size_t)(p - start) * 2 + 1] * k;
	}
	gate = g;
	int64_t used = std::min(at + (int64_t)frames, end) - start;
	if (used > 0) { buf.erase(buf.begin(), buf.begin() + (size_t)used * 2); start += used; }
}
