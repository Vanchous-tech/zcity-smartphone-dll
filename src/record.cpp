// Запись: кадры и звук уходят в кодировщик Windows (Media Foundation) из отдельного потока.
#include "ztphone.h"
#include <initguid.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <math.h>
#include <algorithm>

// Библиотеки берём на ходу: в Windows N их может не быть, модуль всё равно должен загрузиться и объяснить причину
static struct {
	HRESULT(WINAPI* Startup)(ULONG, DWORD);
	HRESULT(WINAPI* MediaType)(IMFMediaType**);
	HRESULT(WINAPI* Sample)(IMFSample**);
	HRESULT(WINAPI* Buffer)(DWORD, IMFMediaBuffer**);
	HRESULT(WINAPI* Attributes)(IMFAttributes**, UINT32);
	HRESULT(WINAPI* Writer)(LPCWSTR, IMFByteStream*, IMFAttributes*, IMFSinkWriter**);
} mf;
static bool LoadMF(std::string& err)
{
	static int ok;
	if (ok > 0) return true;
	HMODULE a = LoadLibraryW(L"mfplat.dll"), b = LoadLibraryW(L"mfreadwrite.dll");
	if (a && b) {
		mf.Startup = (decltype(mf.Startup))GetProcAddress(a, "MFStartup");
		mf.MediaType = (decltype(mf.MediaType))GetProcAddress(a, "MFCreateMediaType");
		mf.Sample = (decltype(mf.Sample))GetProcAddress(a, "MFCreateSample");
		mf.Buffer = (decltype(mf.Buffer))GetProcAddress(a, "MFCreateMemoryBuffer");
		mf.Attributes = (decltype(mf.Attributes))GetProcAddress(a, "MFCreateAttributes");
		mf.Writer = (decltype(mf.Writer))GetProcAddress(b, "MFCreateSinkWriterFromURL");
	}
	if (!mf.Startup || !mf.MediaType || !mf.Sample || !mf.Buffer || !mf.Attributes || !mf.Writer) { err = "в Windows нет Media Foundation, поставьте Media Feature Pack"; return false; }
	HRESULT hr = mf.Startup(MF_VERSION, MFSTARTUP_LITE);
	if (FAILED(hr)) { err = Err("Media Foundation", hr); return false; }
	ok = 1;
	return true;
}
template <class T> static void Rel(T*& p) { if (p) { p->Release(); p = nullptr; } }

// BT.709, ограниченный диапазон: так картинку поймут все плееры
void ToNV12(const uint8_t* src, int pitch, bool rgba, int w, int h, uint8_t* Y, uint8_t* UV)
{
	const int R = rgba ? 0 : 2, B = rgba ? 2 : 0;
	for (int y = 0; y < h; y++) {
		const uint8_t* s = src + (size_t)y * pitch; uint8_t* d = Y + (size_t)y * w;
		for (int x = 0; x < w; x++) d[x] = (uint8_t)(16 + ((47 * s[x * 4 + R] + 157 * s[x * 4 + 1] + 16 * s[x * 4 + B] + 128) >> 8));
	}
	for (int y = 0; y < h / 2; y++) {
		const uint8_t *a = src + (size_t)y * 2 * pitch, *b = a + pitch; uint8_t* d = UV + (size_t)y * w;
		for (int x = 0; x < w / 2; x++) {
			const uint8_t *p = a + x * 8, *q = b + x * 8;
			int r = p[R] + p[4 + R] + q[R] + q[4 + R], g = p[1] + p[5] + q[1] + q[5], u = p[B] + p[4 + B] + q[B] + q[4 + B];
			d[x * 2] = (uint8_t)((-26 * r - 86 * g + 112 * u + 512 + 131072) >> 10);
			d[x * 2 + 1] = (uint8_t)((112 * r - 102 * g - 10 * u + 512 + 131072) >> 10);
		}
	}
}

struct Recorder {
	RecParams p; int64_t t0 = 0; HANDLE th = nullptr;
	volatile LONG running = 0, stop = 0, abort = 0;
	int64_t stopAt = 0;
	AudioTrack game, mic; bool useGame = false, useMic = false;
	SRWLOCK lock = SRWLOCK_INIT; RecStatus st;
	std::vector<std::wstring> junk;     // пустые файлы неудачных попыток
	IMFSinkWriter* w = nullptr; DWORD sv = 0, sa = 0; bool audio = false;
	void Set(const char* s, const std::string& e = "") { Lock l(lock); st.state = s; if (!e.empty()) st.err = e; }
};
static volatile LONG g_cardBad;         // видеокарта сорвала запись: дальше кодируем процессором
static Recorder* g_rec;                 // последняя запись; освобождается, когда начинается следующая

static HRESULT VideoTypes(Recorder& r)
{
	IMFMediaType *o = nullptr, *i = nullptr; IMFAttributes* enc = nullptr;
	HRESULT hr = mf.MediaType(&o);
	if (SUCCEEDED(hr)) {
		o->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); o->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
		o->SetUINT32(MF_MT_AVG_BITRATE, r.p.kbps * 1000); o->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
		o->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
		MFSetAttributeSize(o, MF_MT_FRAME_SIZE, r.p.w, r.p.h); MFSetAttributeRatio(o, MF_MT_FRAME_RATE, r.p.fps, 1); MFSetAttributeRatio(o, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
		o->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709); o->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709); o->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709); o->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
		hr = r.w->AddStream(o, &r.sv);
	}
	if (SUCCEEDED(hr)) hr = mf.MediaType(&i);
	if (SUCCEEDED(hr)) {
		i->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); i->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
		i->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive); i->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
		i->SetUINT32(MF_MT_DEFAULT_STRIDE, r.p.w); i->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE); i->SetUINT32(MF_MT_SAMPLE_SIZE, r.p.w * r.p.h * 3 / 2);
		MFSetAttributeSize(i, MF_MT_FRAME_SIZE, r.p.w, r.p.h); MFSetAttributeRatio(i, MF_MT_FRAME_RATE, r.p.fps, 1); MFSetAttributeRatio(i, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
		i->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709); i->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709); i->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709); i->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
		if (SUCCEEDED(mf.Attributes(&enc, 2))) { enc->SetUINT32(CODECAPI_AVEncMPVGOPSize, r.p.fps * 2); hr = r.w->SetInputMediaType(r.sv, i, enc); }
		if (!enc || FAILED(hr)) hr = r.w->SetInputMediaType(r.sv, i, nullptr);
	}
	Rel(o); Rel(i); Rel(enc);
	return hr;
}
static HRESULT AudioTypes(Recorder& r)
{
	IMFMediaType *o = nullptr, *i = nullptr;
	HRESULT hr = mf.MediaType(&o);
	if (SUCCEEDED(hr)) {
		o->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio); o->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
		o->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, RATE); o->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2); o->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
		o->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 20000); // 160 кбит/с
		hr = r.w->AddStream(o, &r.sa);
	}
	if (SUCCEEDED(hr)) hr = mf.MediaType(&i);
	if (SUCCEEDED(hr)) {
		i->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio); i->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
		i->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, RATE); i->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2); i->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
		i->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4); i->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, RATE * 4); i->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
		hr = r.w->SetInputMediaType(r.sa, i, nullptr);
	}
	Rel(o); Rel(i);
	return hr;
}
// Открывает файл. Не вышло со звуком - пишем без него, не вышло на видеокарте - кодируем процессором
static HRESULT Open(Recorder& r, bool hw, bool snd)
{
	IMFAttributes* a = nullptr;
	mf.Attributes(&a, 3);
	if (a) { a->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4); a->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, hw); a->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE); }
	HRESULT hr = mf.Writer(r.p.path.c_str(), nullptr, a, &r.w);
	Rel(a);
	if (SUCCEEDED(hr)) hr = VideoTypes(r);
	HRESULT ha = S_OK;
	if (SUCCEEDED(hr) && snd) { ha = AudioTypes(r); if (FAILED(ha)) hr = ha; }
	if (SUCCEEDED(hr)) hr = r.w->BeginWriting();
	r.audio = snd && SUCCEEDED(hr);
	if (FAILED(hr) && r.w) { // файл закрывает только сам приёмник, иначе он останется занят
		IMFMediaSink* ms = nullptr; const GUID none = {};
		if (SUCCEEDED(r.w->GetServiceForStream(MF_SINK_WRITER_MEDIASINK, none, IID_IMFMediaSink, (void**)&ms)) && ms) { ms->Shutdown(); ms->Release(); }
	}
	if (FAILED(hr)) { Rel(r.w); if (!DeleteFileW(r.p.path.c_str())) r.junk.push_back(r.p.path); }
	return hr;
}
// Windows может молча взять кодировщик на процессоре, поэтому спрашиваем его самого
static bool OnCard(Recorder& r)
{
	IMFTransform* t = nullptr; IMFAttributes* a = nullptr; const GUID none = {}; UINT32 n = 0, as = 0;
	if (FAILED(r.w->GetServiceForStream(r.sv, none, IID_IMFTransform, (void**)&t)) || !t) return false;
	if (SUCCEEDED(t->GetAttributes(&a)) && a) { if (FAILED(a->GetStringLength(MFT_ENUM_HARDWARE_URL_Attribute, &n))) n = 0; a->GetUINT32(MF_TRANSFORM_ASYNC, &as); }
	Rel(a); Rel(t);
	return n || as;
}
static HRESULT Put(Recorder& r, DWORD stream, const void* d, size_t n, int64_t at, int64_t dur, void (*fill)(uint8_t*, const void*, Recorder&) = nullptr)
{
	IMFMediaBuffer* b = nullptr; IMFSample* s = nullptr; BYTE* q = nullptr;
	HRESULT hr = mf.Buffer((DWORD)n, &b);
	if (SUCCEEDED(hr)) hr = b->Lock(&q, nullptr, nullptr);
	if (SUCCEEDED(hr)) { if (fill) fill(q, d, r); else memcpy(q, d, n); b->Unlock(); b->SetCurrentLength((DWORD)n); hr = mf.Sample(&s); }
	if (SUCCEEDED(hr)) { s->AddBuffer(b); s->SetSampleTime(at); s->SetSampleDuration(dur); hr = r.w->WriteSample(stream, s); }
	Rel(s); Rel(b);
	return hr;
}
static void FillVideo(uint8_t* q, const void* d, Recorder& r) { auto* f = (const Frame*)d; ToNV12(f->px.data(), f->pitch, f->rgba, r.p.w, r.p.h, q, q + (size_t)r.p.w * r.p.h); }

static void Work(Recorder& r)
{
	std::string e;
	HRESULT hr = E_FAIL;
	bool snd = r.useGame || r.useMic, hw = r.p.hw && !g_cardBad;
	const std::wstring base = r.p.path.substr(0, r.p.path.size() - 4);
	int tries = 0; bool card = false;
	for (int tr = 0; tr < 4 && FAILED(hr); tr++) { // видеокарта+звук, процессор+звук, видеокарта, процессор
		bool h = !(tr & 1), s = tr < 2;
		if ((h && !hw) || (s && !snd)) continue;
		if (tries++) r.p.path = base + L"_t" + std::to_wstring(tries) + L".mp4";
		hr = Open(r, h, s);
		if (SUCCEEDED(hr)) { card = h && OnCard(r); Lock l(r.lock); r.st.enc = card ? "видеокарта" : "процессор"; if (snd && !s) r.st.err = "звук не кодируется"; }
	}
	{ size_t k = r.p.path.find_last_of(L'\\'); std::wstring n = r.p.path.substr(k + 1); Lock l(r.lock); r.st.file.assign(n.begin(), n.end()); }
	if (FAILED(hr)) { r.Set("error", Err("кодировщик H.264", hr)); CaptureStop(); r.game.End(); r.mic.End(); return; }
	{ Lock l(r.lock); if (r.st.state == "start") r.st.state = "rec"; }
	const size_t CH = 1024;
	std::vector<float> mix(CH * 2); std::vector<int16_t> pcm(CH * 2);
	int64_t done = 0, lastT = -1; int frames = 0, late = 0; unsigned skip = 0; double end = 0;
	const int64_t fdur = 10000000 / r.p.fps;
	int64_t stopSeen = 0;
	auto Sound = [&](int64_t upto) {
		while (r.audio && SUCCEEDED(hr) && done + (int64_t)CH <= upto) {
			std::fill(mix.begin(), mix.end(), 0.f);
			if (r.useGame) r.game.Mix(done, CH, r.p.game, mix.data());
			if (r.useMic) r.mic.Mix(done, CH, r.p.mic, mix.data());
			for (size_t i = 0; i < mix.size(); i++) { float v = mix[i]; if (fabsf(v) > 0.8f) v = copysignf(0.8f + 0.2f * tanhf((fabsf(v) - 0.8f) / 0.2f), v); pcm[i] = (int16_t)lrintf(v * 32767.f); }
			hr = Put(r, r.sa, pcm.data(), pcm.size() * 2, done * 10000000 / RATE, (int64_t)CH * 10000000 / RATE);
			done += CH;
		}
	};
	while (SUCCEEDED(hr)) {
		Frame f; bool any = false;
		while (SUCCEEDED(hr) && CapturePop(f)) {
			any = true;
			int64_t at = (int64_t)(f.t * 1e7);
			MF_SINK_WRITER_STATISTICS ss; memset(&ss, 0, sizeof ss); ss.cb = sizeof ss;
			// Слабый компьютер: лучше пропустить кадр, чем съесть память. Каждый восьмой всё равно отдаём: кодировщик с запасом без новых кадров стоял бы вечно
			bool behind = SUCCEEDED(r.w->GetStatistics(r.sv, &ss)) && ss.qwNumSamplesReceived > ss.qwNumSamplesEncoded + 60 && (++skip & 7);
			if (at <= lastT || behind) late++;
			else { hr = Put(r, r.sv, &f, (size_t)r.p.w * r.p.h * 3 / 2, at, fdur, FillVideo); lastT = at; frames++; end = f.t + 1.0 / r.p.fps; }
			CaptureRecycle(f);
		}
		int64_t now = Now100() - r.t0;
		int64_t lim = r.stop ? std::min(now - 3000000, r.stopAt) : now - 3000000; // звук приходит с опозданием, ждём 0,3 с
		Sound(lim * RATE / 10000000);
		{
			int m, g, d; std::string ce; CaptureStats(m, g, d, ce);
			LARGE_INTEGER sz = {}; WIN32_FILE_ATTRIBUTE_DATA fa;
			if (GetFileAttributesExW(r.p.path.c_str(), GetFileExInfoStandard, &fa)) { sz.HighPart = fa.nFileSizeHigh; sz.LowPart = fa.nFileSizeLow; }
			Lock l(r.lock);
			r.st.frames = frames; r.st.dropped = d + late; r.st.secs = end; r.st.size = (double)sz.QuadPart;
			if (!ce.empty() && !frames) { e = ce; hr = E_ABORT; }
			else if (!m && !r.stop && now > 50000000) { e = "игра не отдаёт кадры"; hr = E_ABORT; }
		}
		if (now > (int64_t)r.p.maxSec * 10000000 && !r.stop) RecAbort();
		if (r.stop) {
			if (!stopSeen) { stopSeen = Now100(); r.Set("saving"); }
			bool cap = CaptureDone() || r.abort || Now100() - stopSeen > 20000000; // последняя метка могла не дойти: игра свёрнута
			if (cap && !any && Now100() - r.t0 - r.stopAt > 4000000) break;
		}
		if (!any) Sleep(4);
	}
	CaptureStop();
	r.game.End(); r.mic.End();
	if (SUCCEEDED(hr)) Sound((int64_t)(std::max(end, 0.1) * RATE));
	if (SUCCEEDED(hr) && !frames) { e = "ни одного кадра"; hr = E_ABORT; }
	HRESULT hf = r.w->Finalize();
	Rel(r.w);
	for (auto& j : r.junk) DeleteFileW(j.c_str());
	if (SUCCEEDED(hr)) hr = hf;
	if (FAILED(hr) && e.empty() && card) { g_cardBad = 1; e = Err("видеокарта сорвала запись, следующая пойдёт на процессоре", hr); }
	if (FAILED(hr)) { r.Set("error", e.empty() ? Err("запись файла", hr) : e); if (!frames) DeleteFileW(r.p.path.c_str()); return; }
	WIN32_FILE_ATTRIBUTE_DATA fa;
	Lock l(r.lock);
	if (GetFileAttributesExW(r.p.path.c_str(), GetFileExInfoStandard, &fa)) r.st.size = fa.nFileSizeHigh * 4294967296.0 + fa.nFileSizeLow;
	r.st.state = "done";
}
static DWORD WINAPI Thread(void* p)
{
	Recorder& r = *(Recorder*)p;
	HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	Work(r);
	if (SUCCEEDED(co)) CoUninitialize();
	InterlockedExchange(&r.running, 0);
	return 0;
}

bool RecActive() { return g_rec && g_rec->running; }
bool RecStart(const RecParams& p, std::string& err)
{
	if (RecActive()) { err = "прошлая запись ещё сохраняется"; return false; }
	if (!LoadMF(err) || !CaptureStart(p.w, p.h, err)) return false;
	if (g_rec) { if (g_rec->th) { WaitForSingleObject(g_rec->th, INFINITE); CloseHandle(g_rec->th); } delete g_rec; }
	Recorder* r = g_rec = new Recorder;
	r->p = p; r->t0 = Now100(); r->st.state = "start"; r->running = 1;
	r->useGame = p.game > 0; r->useMic = p.mic > 0;
	if (r->useGame) r->game.Begin(false, r->t0);
	if (r->useMic) r->mic.Begin(true, r->t0);
	r->th = CreateThread(nullptr, 0, Thread, r, 0, nullptr);
	return true;
}
uint8_t RecMark(bool last)
{
	if (!RecActive() || g_rec->stop) return 0;
	int64_t t = Now100() - g_rec->t0;
	uint8_t k = CaptureMark(t / 1e7, last);
	if (last) { g_rec->stopAt = t; InterlockedExchange(&g_rec->stop, 1); }
	return k;
}
void RecAbort()
{
	if (!RecActive() || g_rec->stop) return;
	g_rec->stopAt = Now100() - g_rec->t0;
	InterlockedExchange(&g_rec->abort, 1); InterlockedExchange(&g_rec->stop, 1);
}
void RecTalk(bool on) { if (g_rec && g_rec->useMic) InterlockedExchange(&g_rec->mic.talk, on ? 1 : 0); }
static std::string TrackState(AudioTrack& t, bool on) { return !on ? "" : t.state < 0 ? t.err : t.state ? "ok" : "wait"; }
RecStatus RecGet()
{
	if (!g_rec) { RecStatus s; s.state = "idle"; return s; }
	Lock l(g_rec->lock);
	RecStatus s = g_rec->st;
	s.game = TrackState(g_rec->game, g_rec->useGame); s.mic = TrackState(g_rec->mic, g_rec->useMic);
	return s;
}
bool RecWait(DWORD ms) { return !g_rec || !g_rec->th || WaitForSingleObject(g_rec->th, ms) == WAIT_OBJECT_0; }
