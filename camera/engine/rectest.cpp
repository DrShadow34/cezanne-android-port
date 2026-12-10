/*
 * rectest: record a few seconds through AAudio with an input preset (the
 * audio policy's device choice for that source) into a WAV file.
 * usage: rectest <generic|camcorder|voicerec|unprocessed> <seconds> <out.wav>
 */
#include <aaudio/AAudio.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

int main(int argc, char **argv)
{
	setvbuf(stdout, nullptr, _IOLBF, 0);
	if (argc < 4)
		return 1;
	aaudio_input_preset_t preset = AAUDIO_INPUT_PRESET_GENERIC;
	if (!strcmp(argv[1], "camcorder")) preset = AAUDIO_INPUT_PRESET_CAMCORDER;
	if (!strcmp(argv[1], "voicerec")) preset = AAUDIO_INPUT_PRESET_VOICE_RECOGNITION;
	if (!strcmp(argv[1], "unprocessed")) preset = AAUDIO_INPUT_PRESET_UNPROCESSED;
	const int seconds = atoi(argv[2]);

	AAudioStreamBuilder *b;
	AAudio_createStreamBuilder(&b);
	AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_INPUT);
	AAudioStreamBuilder_setInputPreset(b, preset);
	AAudioStreamBuilder_setSampleRate(b, 48000);
	AAudioStreamBuilder_setChannelCount(b, 2);
	AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
	AAudioStream *s;
	aaudio_result_t r = AAudioStreamBuilder_openStream(b, &s);
	if (r) {
		printf("open: %s\n", AAudio_convertResultToText(r));
		return 1;
	}
	const int rate = AAudioStream_getSampleRate(s), ch = AAudioStream_getChannelCount(s);
	printf("rate %d channels %d device %d\n", rate, ch, AAudioStream_getDeviceId(s));
	AAudioStream_requestStart(s);
	std::vector<int16_t> pcm(size_t(rate) * ch * seconds);
	size_t got = 0;
	while (got < pcm.size() / ch) {
		int want = std::min<size_t>(1024, pcm.size() / ch - got);
		int n = AAudioStream_read(s, pcm.data() + got * ch, want, 1000000000LL);
		if (n < 0) {
			printf("read: %s\n", AAudio_convertResultToText(n));
			break;
		}
		got += n;
	}
	AAudioStream_requestStop(s);
	AAudioStream_close(s);
	for (int c = 0; c < ch; c++) {
		double sum = 0;
		for (size_t i = 0; i < got; i++)
			sum += double(pcm[i * ch + c]) * pcm[i * ch + c];
		printf("channel %d: %.1f dBFS RMS\n", c, 10 * log10(sum / (got ? got : 1) / 32768.0 / 32768.0 + 1e-12));
	}
	FILE *f = fopen(argv[3], "wb");
	uint32_t dataBytes = got * ch * 2, v;
	fwrite("RIFF", 1, 4, f); v = 36 + dataBytes; fwrite(&v, 4, 1, f);
	fwrite("WAVEfmt ", 1, 8, f); v = 16; fwrite(&v, 4, 1, f);
	uint16_t fmt = 1, chs = ch, bits = 16, align = ch * 2;
	fwrite(&fmt, 2, 1, f); fwrite(&chs, 2, 1, f); v = rate; fwrite(&v, 4, 1, f);
	v = rate * align; fwrite(&v, 4, 1, f); fwrite(&align, 2, 1, f); fwrite(&bits, 2, 1, f);
	fwrite("data", 1, 4, f); fwrite(&dataBytes, 4, 1, f);
	fwrite(pcm.data(), 2, got * ch, f);
	fclose(f);
	return 0;
}
