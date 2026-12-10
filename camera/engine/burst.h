/*
 * The store behind a raw burst: frames copied out of the capture path at
 * the sensor's rate, compressed on worker threads (the difference to the
 * same-colour pixel on the left as two byte planes, then zstd level 1:
 * about half of the frame packed to 10 bits, ~750 MB/s of raw a big core)
 * and written to one file in their order; RAM carries what the storage
 * does not take in time. Afterwards the frames are read back one by one.
 */
#pragma once

#include <stdint.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct ZSTD_CCtx_s;
struct ZSTD_DCtx_s;

namespace czburst {

struct Stats {
	int64_t stored = 0;		/* frames taken */
	int64_t dropped = 0;		/* frames refused: a budget was full */
	int64_t written = 0;		/* frames in the file */
	int64_t fileBytes = 0;
	int64_t ramBytes = 0;		/* waiting for a compressor or the writer */
	int64_t ramPeak = 0;
	int64_t firstNs = 0, lastNs = 0;	/* timestamps of the first / last frame taken */
	bool full = false;
};

class Store
{
public:
	~Store();

	/* stride in bytes of a row of 16-bit samples; false: the file cannot be made */
	bool open(const std::string &path, unsigned int stride, int64_t ramBudget,
		  int64_t fileBudget, unsigned int compressors = 5);
	/* a frame from the capture thread: copied, never blocks; false: dropped */
	bool put(const void *data, size_t size, uint64_t timestampNs);
	/* no more frames: returns when all of them are in the file */
	void finish();
	Stats stats();

	/* after finish(): the frames in their order; false at the end */
	bool rewind(unsigned int decoders = 3);
	bool next(std::vector<uint8_t> *raw, uint64_t *timestampNs);
	/* closes and removes the file */
	void close();

private:
	struct Frame {
		uint64_t index;
		uint64_t timestamp;
		uint32_t rawSize;
		std::unique_ptr<uint8_t[]> raw;	/* until compressed */
		std::unique_ptr<uint8_t[]> data;	/* compressed */
		size_t dataSize = 0;
	};
	struct Header {
		uint32_t magic;
		uint32_t size;		/* compressed bytes after the header */
		uint32_t rawSize;
		uint32_t reserved;
		uint64_t timestamp;
	};

	void compressLoop();
	void writeLoop();
	/*
	 * A frame is packed piece by piece (whole rows, about kPiece bytes:
	 * filtered into a buffer that stays in the core's cache, then one
	 * zstd frame each, one after another): filtering the whole frame
	 * first sent 24 MB more through the memory, and with five threads
	 * at it the memory was what limited them.
	 */
	static constexpr size_t kPiece = 96 * 1024;
	size_t pieceBytes() const { return std::max<size_t>(1, kPiece / stride_) * stride_; }
	size_t packedBound(size_t rawSize) const;
	void filter(const uint8_t *raw, size_t size, uint8_t *out) const;
	void unfilter(const uint8_t *in, size_t size, uint8_t *raw) const;
	bool flushBlock(bool last);

	std::string path_;
	unsigned int stride_ = 0;
	int64_t ramBudget_ = 0, fileBudget_ = 0;
	int fd_ = -1;

	std::mutex lock_;
	std::condition_variable rawCv_, doneCv_, idleCv_;
	std::deque<Frame> raw_;			/* waiting for a compressor */
	std::map<uint64_t, Frame> done_;	/* compressed, waiting for their turn */
	uint64_t nextIndex_ = 0, nextWrite_ = 0;
	unsigned int busy_ = 0;
	bool stopping_ = false, failed_ = false;
	Stats stats_;
	std::vector<std::thread> threads_;
	/*
	 * Raw frames' memory goes round: a fresh 24 MB block a frame is 6000
	 * page faults on the capture thread.
	 */
	std::vector<std::unique_ptr<uint8_t[]>> pool_;
	size_t poolSize_ = 0;
	/*
	 * The compressed frames' too (each of the worst case's size, used
	 * as far as the frame needs): blocks of megabytes made and freed
	 * on five threads kept the kernel busier than the compression did.
	 */
	std::vector<std::unique_ptr<uint8_t[]>> packedPool_;
	size_t packedSize_ = 0;
	int64_t putNs_ = 0, putMaxNs_ = 0, packNs_ = 0;

	/* the writer's block: O_DIRECT wants aligned memory and sizes */
	uint8_t *block_ = nullptr;
	size_t blockFill_ = 0;

	/*
	 * Reading back: one thread reads the records, a few decode them (zstd,
	 * the differences summed up again: ~8 ms a 1080p frame on one core),
	 * next() hands them out in order. At most kAhead frames are decoded
	 * ahead of the reader's user.
	 */
	struct Packed {
		uint64_t index;
		Header header;
		std::vector<uint8_t> data;
	};
	struct Decoded {
		uint64_t timestamp;
		std::vector<uint8_t> raw;
	};
	void readLoop();
	void decodeLoop();
	void stopReading();
	static constexpr size_t kAhead = 8;

	int readFd_ = -1;
	int64_t readBytes_ = 0;
	std::mutex readLock_;
	std::condition_variable packedCv_, decodedCv_, spaceCv_;
	std::deque<Packed> packed_;
	std::map<uint64_t, Decoded> decoded_;
	uint64_t readIndex_ = 0, nextOut_ = 0;
	unsigned int decoding_ = 0;
	bool readEof_ = false, readStop_ = false;
	std::vector<std::thread> readers_;
};

} /* namespace czburst */
