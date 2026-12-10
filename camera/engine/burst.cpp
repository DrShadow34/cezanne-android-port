/* the store behind a raw burst (see burst.h) */
#include "burst.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>

#include <android/log.h>
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>

#define TAG "czcam-burst"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

namespace czburst {

namespace {
constexpr uint32_t kMagic = 0x74737262;		/* "brst" */
constexpr size_t kBlock = 8u << 20;
constexpr size_t kAlign = 4096;
constexpr int kLevel = 1;
} /* namespace */

Store::~Store()
{
	close();
}

bool Store::open(const std::string &path, unsigned int stride, int64_t ramBudget,
		 int64_t fileBudget, unsigned int compressors)
{
	close();
	path_ = path;
	stride_ = stride;
	ramBudget_ = ramBudget;
	fileBudget_ = fileBudget;
	fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_DIRECT | O_CLOEXEC, 0600);
	if (fd_ < 0) {
		LOGE("%s: %s", path.c_str(), strerror(errno));
		return false;
	}
	if (posix_memalign(reinterpret_cast<void **>(&block_), kAlign, kBlock)) {
		::close(fd_);
		fd_ = -1;
		return false;
	}
	blockFill_ = 0;
	stats_ = Stats();
	nextIndex_ = nextWrite_ = 0;
	busy_ = 0;
	stopping_ = failed_ = false;
	for (unsigned int i = 0; i < compressors; i++)
		threads_.emplace_back([this] { compressLoop(); });
	threads_.emplace_back([this] { writeLoop(); });
	return true;
}

bool Store::put(const void *data, size_t size, uint64_t timestampNs)
{
	std::unique_lock<std::mutex> l(lock_);
	if (fd_ < 0 || stopping_ || failed_)
		return false;
	if (stats_.ramBytes + int64_t(size) > ramBudget_ || stats_.fileBytes >= fileBudget_) {
		stats_.full = true;
		stats_.dropped++;
		return false;
	}
	stats_.ramBytes += size;
	stats_.ramPeak = std::max(stats_.ramPeak, stats_.ramBytes);
	if (!stats_.stored)
		stats_.firstNs = timestampNs;
	stats_.lastNs = timestampNs;
	stats_.stored++;
	const uint64_t index = nextIndex_++;

	Frame f;
	f.index = index;
	f.timestamp = timestampNs;
	f.rawSize = size;
	if (size == poolSize_ && !pool_.empty()) {
		f.raw = std::move(pool_.back());
		pool_.pop_back();
	}
	l.unlock();

	/* the copy outside the lock: 4 MB, a millisecond (24 MB in the 60 fps mode) */
	timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	if (!f.raw)
		f.raw.reset(new uint8_t[size]);
	memcpy(f.raw.get(), data, size);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	const int64_t ns = (t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec);

	l.lock();
	putNs_ += ns;
	putMaxNs_ = std::max(putMaxNs_, ns);
	raw_.push_back(std::move(f));
	l.unlock();
	rawCv_.notify_one();
	return true;
}

/*
 * A row of 16-bit samples (little endian, 10 bits used) of a Bayer
 * pattern: the same colour is two samples to the left. The differences,
 * zigzag coded, are small numbers: their low bytes in one plane, the high
 * bytes (nearly all zero) in another.
 */
void Store::filter(const uint8_t *raw, size_t size, uint8_t *out) const
{
	const size_t samples = size / 2, row = stride_ / 2;
	const uint16_t *in = reinterpret_cast<const uint16_t *>(raw);
	uint8_t *lo = out, *hi = out + samples;
	for (size_t start = 0; start < samples; start += row) {
		const size_t n = std::min(row, samples - start);
		const uint16_t *r = in + start;
		for (size_t x = 0; x < n; x++) {
			unsigned z = r[x];
			if (x >= 2) {
				const int d = int(r[x]) - int(r[x - 2]);
				z = unsigned((d << 1) ^ (d >> 31));
			}
			lo[start + x] = uint8_t(z);
			hi[start + x] = uint8_t(z >> 8);
		}
	}
}

size_t Store::packedBound(size_t rawSize) const
{
	const size_t piece = pieceBytes();
	return (rawSize / piece + 1) * ZSTD_compressBound(piece);
}

void Store::unfilter(const uint8_t *in, size_t size, uint8_t *raw) const
{
	const size_t samples = size / 2, row = stride_ / 2;
	uint16_t *out = reinterpret_cast<uint16_t *>(raw);
	const uint8_t *lo = in, *hi = in + samples;
	for (size_t start = 0; start < samples; start += row) {
		const size_t n = std::min(row, samples - start);
		uint16_t *r = out + start;
		for (size_t x = 0; x < n; x++) {
			const unsigned z = lo[start + x] | unsigned(hi[start + x]) << 8;
			if (x >= 2)
				r[x] = uint16_t(int(r[x - 2]) + (int(z >> 1) ^ -int(z & 1)));
			else
				r[x] = uint16_t(z);
		}
	}
}

/*
 * The store's threads on every core: the camera HAL keeps its process on
 * the big ones during fast streams, where the pipeline's thread, the ISP
 * and two compressors left no room (the 60 fps mode's 1.4 GB/s of raw
 * frames lost every sixth frame); the little cores compress too.
 */
static void anyCore()
{
	cpu_set_t set;
	CPU_ZERO(&set);
	for (int i = 0; i < 16; i++)
		CPU_SET(i, &set);
	sched_setaffinity(0, sizeof(set), &set);
}

void Store::compressLoop()
{
	anyCore();
	ZSTD_CCtx *cctx = ZSTD_createCCtx();
	ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, kLevel);
	/*
	 * Nothing repeats in sensor noise: the entropy coding is all the gain
	 * (levels 1 to -20 gave the same size, and nearly the same time), and
	 * small tables stay out of the cache's way.
	 */
	ZSTD_CCtx_setParameter(cctx, ZSTD_c_windowLog, 17);
	ZSTD_CCtx_setParameter(cctx, ZSTD_c_hashLog, 10);
	const size_t piece = pieceBytes();
	std::vector<uint8_t> filtered(piece);
	std::unique_lock<std::mutex> l(lock_);
	while (true) {
		rawCv_.wait(l, [this] { return stopping_ || !raw_.empty(); });
		if (raw_.empty())
			break;
		Frame f = std::move(raw_.front());
		raw_.pop_front();
		busy_++;
		const size_t bound = packedBound(f.rawSize);
		std::unique_ptr<uint8_t[]> out;
		if (bound == packedSize_ && !packedPool_.empty()) {
			out = std::move(packedPool_.back());
			packedPool_.pop_back();
		}
		l.unlock();

		if (!out)
			out.reset(new uint8_t[bound]);
		timespec t0, t1;
		clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t0);
		size_t n = 0;
		bool ok = true;
		for (size_t off = 0; off < f.rawSize && ok; off += piece) {
			const size_t c = std::min(piece, f.rawSize - off);
			filter(f.raw.get() + off, c, filtered.data());
			const size_t r = ZSTD_compress2(cctx, out.get() + n, bound - n,
							filtered.data(), c);
			ok = !ZSTD_isError(r);
			if (ok)
				n += r;
		}
		clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t1);

		l.lock();
		packNs_ += (t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec);
		packedSize_ = bound;
		busy_--;
		if (pool_.empty() || f.rawSize == poolSize_) {
			poolSize_ = f.rawSize;
			if (pool_.size() < 96)
				pool_.push_back(std::move(f.raw));
		}
		f.raw.reset();
		if (!ok) {
			failed_ = true;
		} else {
			/* the compressed frame takes the raw one's place in the budget */
			stats_.ramBytes += int64_t(n) - int64_t(f.rawSize);
			f.data = std::move(out);
			f.dataSize = n;
			done_.emplace(f.index, std::move(f));
		}
		doneCv_.notify_all();
	}
	l.unlock();
	ZSTD_freeCCtx(cctx);
}

/* the block to the file; the last one padded to the alignment */
bool Store::flushBlock(bool last)
{
	size_t n = blockFill_;
	if (!n)
		return true;
	if (last) {
		const size_t padded = (n + kAlign - 1) / kAlign * kAlign;
		memset(block_ + n, 0, padded - n);
		n = padded;
	}
	size_t off = 0;
	while (off < n) {
		const ssize_t w = ::write(fd_, block_ + off, n - off);
		if (w <= 0) {
			LOGE("write: %s", strerror(errno));
			return false;
		}
		off += w;
	}
	blockFill_ = 0;
	return true;
}

void Store::writeLoop()
{
	anyCore();
	std::unique_lock<std::mutex> l(lock_);
	while (true) {
		doneCv_.wait(l, [this] {
			return done_.count(nextWrite_) ||
			       (stopping_ && raw_.empty() && !busy_ && done_.empty());
		});
		auto it = done_.find(nextWrite_);
		if (it == done_.end())
			break;
		Frame f = std::move(it->second);
		done_.erase(it);
		nextWrite_++;
		l.unlock();

		Header h = { kMagic, uint32_t(f.dataSize), f.rawSize, 0, f.timestamp };
		bool ok = true;
		auto append = [&](const uint8_t *p, size_t n) {
			while (n && ok) {
				const size_t c = std::min(n, kBlock - blockFill_);
				memcpy(block_ + blockFill_, p, c);
				blockFill_ += c;
				p += c;
				n -= c;
				if (blockFill_ == kBlock)
					ok = flushBlock(false);
			}
		};
		append(reinterpret_cast<const uint8_t *>(&h), sizeof(h));
		append(f.data.get(), f.dataSize);

		l.lock();
		if (packedBound(f.rawSize) == packedSize_)
			packedPool_.push_back(std::move(f.data));
		f.data.reset();
		stats_.ramBytes -= f.dataSize;
		stats_.fileBytes += sizeof(h) + f.dataSize;
		stats_.written++;
		if (!ok)
			failed_ = true;
		idleCv_.notify_all();
	}
	l.unlock();
	flushBlock(true);
	l.lock();
	idleCv_.notify_all();
}

void Store::finish()
{
	{
		std::lock_guard<std::mutex> l(lock_);
		if (fd_ < 0 || stopping_)
			return;
		stopping_ = true;
	}
	rawCv_.notify_all();
	doneCv_.notify_all();
	for (std::thread &t : threads_)
		t.join();
	threads_.clear();
	fsync(fd_);
	::close(fd_);
	fd_ = -1;
	free(block_);
	block_ = nullptr;
	std::lock_guard<std::mutex> l(lock_);
	pool_.clear();
	packedPool_.clear();
	LOGI("%lld frames, %lld dropped, %.2f GB in the file (%.2f MB a frame), RAM peak %.2f GB, "
	     "copy %.1f ms a frame (longest %.1f), packing %.1f ms of CPU a frame%s",
	     (long long)stats_.written, (long long)stats_.dropped, stats_.fileBytes / 1073741824.0,
	     stats_.written ? stats_.fileBytes / 1048576.0 / stats_.written : 0.0,
	     stats_.ramPeak / 1073741824.0,
	     stats_.stored ? putNs_ / 1e6 / stats_.stored : 0.0, putMaxNs_ / 1e6,
	     stats_.stored ? packNs_ / 1e6 / stats_.stored : 0.0,
	     failed_ ? ", FAILED" : "");
}

Stats Store::stats()
{
	std::lock_guard<std::mutex> l(lock_);
	return stats_;
}

void Store::stopReading()
{
	{
		std::lock_guard<std::mutex> l(readLock_);
		readStop_ = true;
	}
	packedCv_.notify_all();
	decodedCv_.notify_all();
	spaceCv_.notify_all();
	for (std::thread &t : readers_)
		t.join();
	readers_.clear();
	packed_.clear();
	decoded_.clear();
	if (readFd_ >= 0)
		::close(readFd_);
	readFd_ = -1;
}

bool Store::rewind(unsigned int decoders)
{
	stopReading();
	readFd_ = ::open(path_.c_str(), O_RDONLY | O_CLOEXEC);
	if (readFd_ < 0)
		return false;
	{
		std::lock_guard<std::mutex> l(lock_);
		readBytes_ = stats_.fileBytes;
	}
	readIndex_ = nextOut_ = 0;
	decoding_ = 0;
	readEof_ = readStop_ = false;
	readers_.emplace_back([this] { readLoop(); });
	for (unsigned int i = 0; i < decoders; i++)
		readers_.emplace_back([this] { decodeLoop(); });
	return true;
}

/* the records out of the file, as far ahead as the decoders may go */
void Store::readLoop()
{
	std::vector<uint8_t> buf(kBlock);
	size_t pos = 0, fill = 0;
	int64_t left = readBytes_, done = 0;
	auto take = [&](uint8_t *dst, size_t n) {
		while (n) {
			if (pos == fill) {
				const ssize_t r = ::read(readFd_, buf.data(), buf.size());
				if (r <= 0)
					return false;
				/* nothing of it is read twice: out of the page cache again */
				done += r;
				posix_fadvise(readFd_, 0, done, POSIX_FADV_DONTNEED);
				pos = 0;
				fill = r;
			}
			const size_t c = std::min(n, fill - pos);
			memcpy(dst, buf.data() + pos, c);
			pos += c;
			dst += c;
			n -= c;
		}
		return true;
	};
	while (left > 0) {
		Packed p;
		if (!take(reinterpret_cast<uint8_t *>(&p.header), sizeof(p.header)) ||
		    p.header.magic != kMagic || p.header.size > (256u << 20) ||
		    p.header.rawSize > (512u << 20))
			break;
		p.data.resize(p.header.size);
		if (!take(p.data.data(), p.header.size))
			break;
		left -= sizeof(p.header) + p.header.size;

		std::unique_lock<std::mutex> l(readLock_);
		p.index = readIndex_++;
		spaceCv_.wait(l, [&] { return readStop_ || p.index < nextOut_ + kAhead; });
		if (readStop_)
			return;
		packed_.push_back(std::move(p));
		packedCv_.notify_one();
	}
	std::lock_guard<std::mutex> l(readLock_);
	readEof_ = true;
	packedCv_.notify_all();
	decodedCv_.notify_all();
}

void Store::decodeLoop()
{
	ZSTD_DCtx *dctx = ZSTD_createDCtx();
	std::vector<uint8_t> scratch;
	std::unique_lock<std::mutex> l(readLock_);
	while (true) {
		packedCv_.wait(l, [this] { return readStop_ || readEof_ || !packed_.empty(); });
		if (readStop_ || packed_.empty())
			break;
		Packed p = std::move(packed_.front());
		packed_.pop_front();
		decoding_++;
		l.unlock();

		Decoded d;
		d.timestamp = p.header.timestamp;
		scratch.resize(p.header.rawSize);
		const size_t n = ZSTD_decompressDCtx(dctx, scratch.data(), scratch.size(),
						     p.data.data(), p.data.size());
		if (!ZSTD_isError(n) && n == p.header.rawSize) {
			d.raw.resize(p.header.rawSize);
			const size_t piece = pieceBytes();
			for (size_t off = 0; off < n; off += piece)
				unfilter(scratch.data() + off, std::min(piece, n - off),
					 d.raw.data() + off);
		}

		l.lock();
		decoding_--;
		decoded_.emplace(p.index, std::move(d));
		decodedCv_.notify_all();
	}
	l.unlock();
	ZSTD_freeDCtx(dctx);
}

bool Store::next(std::vector<uint8_t> *raw, uint64_t *timestampNs)
{
	std::unique_lock<std::mutex> l(readLock_);
	if (readers_.empty())
		return false;
	decodedCv_.wait(l, [this] {
		return readStop_ || decoded_.count(nextOut_) ||
		       (readEof_ && packed_.empty() && !decoding_);
	});
	auto it = decoded_.find(nextOut_);
	if (readStop_ || it == decoded_.end() || it->second.raw.empty())
		return false;
	raw->swap(it->second.raw);
	*timestampNs = it->second.timestamp;
	decoded_.erase(it);
	nextOut_++;
	spaceCv_.notify_all();
	return true;
}

void Store::close()
{
	finish();
	stopReading();
	if (!path_.empty())
		unlink(path_.c_str());
	path_.clear();
}

} /* namespace czburst */
