#include "common.h"
#include "stdclass.h"
#include "oslib/storage.h"
#include "oslib/i18n.h"
#include "chd.h"
#include "oslib/oslib.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

extern std::atomic<u32> perfDiscBlocked, perfDiscBlockedMaxUs;	// hw/pvr/spg.cpp

struct CHDDisc : Disc
{
	// tracks are padded to a multiple of this many frames
	static constexpr u32 CD_TRACK_PADDING = 4;
	// lead out (01:30:00), lead in (01:00:00) and pregap (00:02:00) between 2 sessions of MIL-CDs
	static constexpr u32 SESSION_GAP = 6750 + 4500 + 150;

	chd_file *chd = nullptr;
	u8* hunk_mem = nullptr;
	u32 old_hunk = 0;

	u32 hunkbytes = 0;
	u32 sph = 0;

	void tryOpen(const char* file);

	// Deadcast: reads are mostly sequential, so the next hunk is decompressed ahead on a thread of its own,
	// into prefetch_mem. chd_read is not thread-safe: reading another hunk waits for the prefetch.
	static constexpr u32 NoHunk = ~0u;
	u8 *prefetch_mem = nullptr;
	u32 totalHunks = 0;
	std::mutex mutex;
	std::condition_variable wake;		// for the prefetcher: a hunk wanted, or stopping
	std::condition_variable done;		// for the reader: the prefetcher is done
	std::thread prefetcher;
	u32 wanted = NoHunk;		// the hunk to decompress ahead
	u32 prefetching = NoHunk;	// the hunk being decompressed ahead
	u32 prefetched = NoHunk;	// the hunk in prefetch_mem
	bool stopping = false;

	// hunk_mem holds hunk after this, else false. The time the caller waits for one not decompressed ahead (the
	// prefetch of another hunk in flight, then the read) goes to the perf line.
	bool readHunk(u32 hunk)
	{
		std::unique_lock<std::mutex> lock(mutex);
		const bool ready = prefetched == hunk && prefetching == NoHunk;
		const auto start = std::chrono::steady_clock::now();
		done.wait(lock, [this] { return prefetching == NoHunk; });
		if (prefetched == hunk)
		{
			std::swap(hunk_mem, prefetch_mem);
			prefetched = NoHunk;
		}
		else if (chd_read(chd, hunk, hunk_mem) != CHDERR_NONE)
			return false;
		if (!ready)
		{
			const u32 us = (u32)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
			perfDiscBlocked++;
			u32 max = perfDiscBlockedMaxUs.load(std::memory_order_relaxed);
			while (us > max && !perfDiscBlockedMaxUs.compare_exchange_weak(max, us))
				;
		}
		if (hunk + 1 < totalHunks)
		{
			wanted = hunk + 1;
			wake.notify_one();
		}
		return true;
	}

	void prefetchLoop()
	{
		ThreadName _("deadcast-chd");
		std::unique_lock<std::mutex> lock(mutex);
		while (true)
		{
			wake.wait(lock, [this] { return wanted != NoHunk || stopping; });
			if (stopping)
				break;
			const u32 hunk = wanted;
			wanted = NoHunk;
			if (hunk == prefetched)
				continue;
			prefetching = hunk;
			prefetched = NoHunk;
			lock.unlock();
			const bool ok = chd_read(chd, hunk, prefetch_mem) == CHDERR_NONE;
			lock.lock();
			prefetching = NoHunk;
			if (ok)
				prefetched = hunk;
			done.notify_all();
		}
	}

	~CHDDisc() override
	{
		if (prefetcher.joinable())
		{
			{
				std::lock_guard<std::mutex> lock(mutex);
				stopping = true;
			}
			wake.notify_one();
			prefetcher.join();
		}
		delete[] hunk_mem;
		delete[] prefetch_mem;

		if (chd)
			chd_close(chd);
	}
};

struct CHDTrack : TrackFile
{
	CHDDisc* disc;
	s32 Offset;
	u32 fmt;
	bool swap_bytes;

	CHDTrack(CHDDisc* disc, s32 Offset, u32 fmt, bool swap_bytes)
	{
		this->disc = disc;
		this->Offset = Offset;
		this->fmt = fmt;
		this->swap_bytes = swap_bytes;
	}

	bool Read(u32 FAD, u8* dst, SectorFormat* sector_type, u8* subcode, SubcodeFormat* subcode_type) override
	{
		u32 fad_offs = FAD + Offset;
		u32 hunk=(fad_offs)/disc->sph;
		if (disc->old_hunk!=hunk)
		{
			if (!disc->readHunk(hunk))
				return false;
			disc->old_hunk = hunk;
		}

		u32 hunk_ofs = fad_offs%disc->sph;

		memcpy(dst, disc->hunk_mem + hunk_ofs * (2352+96), fmt);

		if (swap_bytes)
		{
			for (u32 i = 0; i < fmt; i += 2)
			{
				u8 b = dst[i];
				dst[i] = dst[i + 1];
				dst[i + 1] = b;
			}
		}
		switch (fmt)
		{
		case 2048:
			*sector_type = SECFMT_2048_MODE1;
			break;
		case 2336:
			*sector_type = SECFMT_2336_MODE2;
			break;
		case 2352:
		default:
			*sector_type = SECFMT_2352;
			break;
		}

		//While space is reserved for it, the images contain no actual subcodes
		//memcpy(subcode,disc->hunk_mem+hunk_ofs*(2352+96)+2352,96);
		*subcode_type = SUBFMT_NONE;

		return true;
	}
};

static u32 getSectorSize(const std::string& type)
{
	if (type == "AUDIO")
		return 2352;	// PCM Audio
	else if (type == "MODE1" || type == "MODE1/2048")
		return 2048;	// CDROM Mode1 Data (cooked)
	else if (type == "MODE1_RAW" || type == "MODE1/2352")
		return 2352;	// CDROM Mode1 Data (raw)
	else if (type == "MODE2" || type == "MODE2/2336")
		return 2336;	// CDROM XA Mode2 Data
	else if (type == "MODE2_RAW" || type == "MODE2/2352" || type == "CDI/2352")
		return 2352;	// CDROM XA Mode2 Data

	throw FlycastException(strprintf(i18n::T("chd: track type %s is not supported"), type.c_str()));
}

void CHDDisc::tryOpen(const char* file)
{
	hostfs::File *fp = hostfs::storage().openFile(file, "rb");
	if (fp == nullptr)
	{
		WARN_LOG(COMMON, "Cannot open file '%s' errno %d", file, errno);
		throw FlycastException(strprintf(i18n::T("Cannot open CHD file %s"), file));
	}

	chd_error err = chd_open_file(fp, CHD_OPEN_READ, nullptr, &chd);

	if (err != CHDERR_NONE)
		// libchdr closes the file even in case of error (well, except in one case)
		throw FlycastException(strprintf(i18n::T("Invalid CHD file %s"), file));

	INFO_LOG(GDROM, "chd: parsing file %s", file);

	const chd_header* head = chd_get_header(chd);

	hunkbytes = head->hunkbytes;
	hunk_mem = new u8[hunkbytes];
	prefetch_mem = new u8[hunkbytes];
	totalHunks = head->totalhunks;
	prefetcher = std::thread([this] { prefetchLoop(); });
	old_hunk=0xFFFFFFF;

	sph = hunkbytes/(2352+96);

	if (hunkbytes % (2352 + 96) != 0)
		throw FlycastException(strprintf(i18n::T("Invalid hunkbytes for CHD file %s"), file));

	u32 tag;
	u8 flags;
	char temp[512];
	u32 temp_len;
	u32 total_frames = 150;

	u32 Offset = 0;
	bool isGdrom = head->version < 5;	// MIL-CDs only supported starting with CHD v5
	bool needAudioSwap = false;
	u32 lastPregap = 0;

	for(;;)
	{
		char type[16], subtype[16], pgtype[16], pgsub[16];
		int tkid=-1, frames=0, pregap=0, postgap=0, padframes=0;
		strcpy(subtype, "NONE");
		strcpy(pgtype, "NONE");
		strcpy(pgsub, "NONE");

		err = chd_get_metadata(chd, CDROM_TRACK_METADATA2_TAG, (u32)tracks.size(), temp, sizeof(temp), &temp_len, &tag, &flags);
		if (err == CHDERR_NONE)
		{
			//"TRACK:%d TYPE:%s SUBTYPE:%s FRAMES:%d PREGAP:%d PGTYPE:%s PGSUB:%s POSTGAP:%d"
			sscanf(temp, CDROM_TRACK_METADATA2_FORMAT, &tkid, type, subtype, &frames, &pregap, pgtype, pgsub, &postgap);
			// CD-Rom audio tracks are always stored big-endian
			needAudioSwap = true;
		}
		else if (CHDERR_NONE== (err = chd_get_metadata(chd, CDROM_TRACK_METADATA_TAG, (u32)tracks.size(), temp, sizeof(temp), &temp_len, &tag, &flags)) )
		{
			//CDROM_TRACK_METADATA_FORMAT	"TRACK:%d TYPE:%s SUBTYPE:%s FRAMES:%d"
			sscanf(temp, CDROM_TRACK_METADATA_FORMAT, &tkid, type, subtype, &frames);
			// CD-Rom audio tracks are always stored big-endian
			needAudioSwap = true;
		}
		else
		{
			err = chd_get_metadata(chd, GDROM_OLD_METADATA_TAG, (u32)tracks.size(), temp, sizeof(temp), &temp_len, &tag, &flags);
			if (err != CHDERR_NONE)
			{
				err = chd_get_metadata(chd, GDROM_TRACK_METADATA_TAG, (u32)tracks.size(), temp, sizeof(temp), &temp_len, &tag, &flags);
				if (err == CHDERR_NONE)
					needAudioSwap = true;
			}

			if (err != CHDERR_NONE)
				break;
			//GDROM_TRACK_METADATA_FORMAT	"TRACK:%d TYPE:%s SUBTYPE:%s FRAMES:%d PAD:%d PREGAP:%d PGTYPE:%s PGSUB:%s POSTGAP:%d"
			sscanf(temp, GDROM_TRACK_METADATA_FORMAT, &tkid, type, subtype, &frames, &padframes, &pregap, pgtype, pgsub, &postgap);
			isGdrom = true;
		}

		if (tkid != (int)tracks.size() + 1)
			throw FlycastException(i18n::Ts("Unexpected track number"));

		// Subcode data is stored in the CHD but we don't use it. It doesn't change the sector layout.
		if (strcmp(subtype, "NONE") != 0)
			WARN_LOG(GDROM, "chd: track %d has subcode data (%s). Ignoring", tkid, subtype);
		// Postgap sectors are never stored in the file
		if (postgap != 0)
			WARN_LOG(GDROM, "chd: track %d has a %d frame postgap. Ignoring", tkid, postgap);

		DEBUG_LOG(GDROM, "%s", temp);
		// When PGTYPE is prefixed with 'V', the pregap sectors are included in the track data,
		// and thus counted in FRAMES. Otherwise they only take up space on the disc.
		const u32 pregapInFile = pregap > 0 && pgtype[0] == 'V' ? (u32)pregap : 0;
		if ((int)pregapInFile > frames)
			throw FlycastException(i18n::Ts("Invalid CHD: pregap is longer than the track"));

		Track t;
		// StartFAD is the position of INDEX 01, hence after the pregap
		t.StartFAD = total_frames + pregap;
		lastPregap = pregap;
		total_frames = t.StartFAD + frames - pregapInFile;
		t.EndFAD = total_frames - 1 - padframes;
		t.CTRL = strcmp(type,"AUDIO") == 0 ? 0 : 4;

		u32 sectorSize = getSectorSize(type);
		t.file = new CHDTrack(this, Offset + pregapInFile - t.StartFAD, sectorSize,
							  // audio tracks are byteswapped in recent CHDv5+
							  !t.isDataTrack() && needAudioSwap);

		// CHD files are padded, so we have to respect the offset
		int padded = (frames + CD_TRACK_PADDING - 1) / CD_TRACK_PADDING;
		Offset += padded * CD_TRACK_PADDING;

		tracks.push_back(t);
	}

	if (isGdrom)
	{
		if (total_frames != 549300)
			WARN_LOG(GDROM, "WARNING: chd: Total GD-Rom frames is wrong: %u frames (549300 expected) in %zu tracks", total_frames, tracks.size());
		if (tracks.size() < 3)
			throw FlycastException(i18n::Ts("Invalid CHD: less than 3 tracks"));
		FillGDSession();
	}
	else
	{
		if (tracks.empty())
			throw FlycastException(i18n::Ts("Invalid CHD: no track found"));

		Session ses;
		ses.FirstTrack = 1;
		ses.StartFAD = tracks[0].StartFAD;
		sessions.push_back(ses);
		DEBUG_LOG(GDROM, "session 1: FAD %d", ses.StartFAD);

		// MIL-CDs are multisession CD-Roms whose last session holds the bootable data track.
		// CHD files don't carry any session information so we assume that a multi-track disc
		// ending with a data track is a MIL-CD, and that its last session has a single track.
		if (tracks.size() > 1 && tracks.back().isDataTrack())
		{
			type = CdRom_XA;
			ses.FirstTrack = tracks.size();
			// SESSION_GAP includes the pregap of the first track of the second session.
			// When these sectors are part of the track data they have already been accounted for.
			const u32 gap = SESSION_GAP - std::min(lastPregap, 150u);
			tracks.back().StartFAD += gap;
			tracks.back().EndFAD += gap;
			((CHDTrack *)tracks.back().file)->Offset -= gap;
			ses.StartFAD = tracks.back().StartFAD;
			sessions.push_back(ses);
			DEBUG_LOG(GDROM, "session 2: track %d FAD %d", ses.FirstTrack, ses.StartFAD);

			EndFAD = LeadOut.StartFAD = total_frames + gap;
		}
		else
		{
			// Single-session disc: mixed mode or audio CD. Single-track CD-ROMs aren't
			// supported with the exception of naomi mj1/cdp-10002b.chd
			type = CdRom;
			if (tracks.size() > 1)
				for (const Track& track : tracks)
					if (track.isDataTrack()) {
						type = CdRom_XA;
						break;
					}
			EndFAD = LeadOut.StartFAD = total_frames;
		}
	}
}


Disc* chd_parse(const char* file, std::vector<u8> *digest)
{
#ifdef LIBRETRO
	if (!strstr(&file[strlen(file) - 3], "chd"))
		return nullptr;
#else
	if (get_file_extension(file) != "chd")
		return nullptr;
#endif

	CHDDisc* rv = new CHDDisc();

	try {
		rv->tryOpen(file);
		if (digest != nullptr)
		{
			digest->resize(sizeof(chd_get_header(rv->chd)->sha1));
			memcpy(digest->data(), chd_get_header(rv->chd)->sha1, digest->size());
		}
		return rv;
	} catch (...) {
		delete rv;
		throw;
	}
}
