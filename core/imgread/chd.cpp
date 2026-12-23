// From Flycast, changed for Deadcast by tyrannotorus since 2026-10-30: https://github.com/tyrannotorus/emulator-dreamcast-deadcast
// Changes: Copyright 2026 tyrannotorus
#include "common.h"
#include "stdclass.h"
#include "oslib/storage.h"
#include "oslib/i18n.h"
#include "chd.h"
#include "oslib/oslib.h"
#include "deadcast/device.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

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

	// Deadcast: reads are mostly sequential, so the hunks after the last ones read are decompressed ahead on a
	// thread of its own, into a few slots: up to `ahead` of them after each of two streams (the H700: 16, a game
	// streaming music beside its data served from them; the Brick: 1 after one stream, as it always was). chd_read
	// is not thread-safe: only the prefetcher calls it, and a hunk not decompressed ahead is asked of it first
	// (`urgent`).
	static constexpr u32 NoHunk = ~0u;
	struct Slot
	{
		u32 hunk = NoHunk;
		bool ready = false;		// decompressed; else being decompressed (hunk set) or empty
		u8 *mem = nullptr;
	};
	std::vector<Slot> slots;
	u32 ahead = 1;
	u32 totalHunks = 0;
	std::mutex mutex;
	std::condition_variable wake;		// for the prefetcher: a hunk wanted, or stopping
	std::condition_variable done;		// for the reader: a hunk decompressed
	std::thread prefetcher;
	static constexpr int Streams = 2;
	int streams = 1;
	u32 next[Streams] = { NoHunk, NoHunk };	// each stream's first hunk to decompress ahead
	int recent = 0;							// the stream read last
	u32 urgent = NoHunk;	// the hunk the reader waits for
	bool failed = false;	// the urgent hunk could not be read
	bool stopping = false;

	Slot *slotOf(u32 hunk) {
		for (Slot& slot : slots)
			if (slot.hunk == hunk)
				return &slot;
		return nullptr;
	}

	// hunk_mem holds hunk after this, else false. The time the caller waits for one not decompressed ahead goes to
	// the perf line.
	bool readHunk(u32 hunk)
	{
		std::unique_lock<std::mutex> lock(mutex);
		Slot *slot = slotOf(hunk);
		if (slot == nullptr || !slot->ready)
		{
			const auto start = std::chrono::steady_clock::now();
			urgent = hunk;
			failed = false;
			wake.notify_one();
			done.wait(lock, [&] { slot = slotOf(hunk); return (slot != nullptr && slot->ready) || failed; });
			urgent = NoHunk;
			const u32 us = (u32)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
			perfDiscBlocked++;
			u32 max = perfDiscBlockedMaxUs.load(std::memory_order_relaxed);
			while (us > max && !perfDiscBlockedMaxUs.compare_exchange_weak(max, us))
				;
			if (failed)
				return false;
		}
		// the slot's buffer becomes hunk_mem, the old one the slot's, empty
		std::swap(hunk_mem, slot->mem);
		slot->hunk = NoHunk;
		slot->ready = false;
		// the stream this read continues (it is in or just before its window), else the other one starts here
		int stream = -1;
		for (int i = 0; i < streams; i++)
			if (next[i] != NoHunk && hunk + 1 >= next[i] && hunk < next[i] + ahead)
				stream = i;
		if (stream < 0)
			stream = streams > 1 ? 1 - recent : 0;
		next[stream] = hunk + 1;
		recent = stream;
		wake.notify_one();
		return true;
	}

	int windowOf(u32 hunk) const {
		for (int i = 0; i < streams; i++)
			if (next[i] != NoHunk && hunk >= next[i] && hunk < next[i] + ahead)
				return i;
		return -1;
	}

	// the hunk to decompress now (the urgent one, else the first of the window not in a slot) and the slot for it
	// (an empty one, else one holding a hunk outside the window), or false
	bool pick(u32& hunk, Slot *& slot)
	{
		hunk = NoHunk;
		if (urgent != NoHunk && slotOf(urgent) == nullptr)
			hunk = urgent;
		else
			// the stream read last first
			for (int k = 0; k < streams && hunk == NoHunk; k++)
			{
				const int i = k == 0 ? recent : 1 - recent;
				if (next[i] != NoHunk)
					for (u32 h = next[i]; h < next[i] + ahead && h < totalHunks; h++)
						if (slotOf(h) == nullptr)
						{
							hunk = h;
							break;
						}
			}
		if (hunk == NoHunk)
			return false;
		slot = nullptr;
		for (Slot& s : slots)
		{
			if (s.hunk == NoHunk)
			{
				slot = &s;
				break;
			}
			if (s.ready && windowOf(s.hunk) < 0 && s.hunk != urgent)
				slot = &s;
		}
		return slot != nullptr;
	}

	void prefetchLoop()
	{
		ThreadName _("deadcast-chd");
		std::unique_lock<std::mutex> lock(mutex);
		while (true)
		{
			u32 hunk;
			Slot *slot;
			wake.wait(lock, [&] { return stopping || pick(hunk, slot); });
			if (stopping)
				break;
			slot->hunk = hunk;
			slot->ready = false;
			u8 *mem = slot->mem;
			lock.unlock();
			const bool ok = chd_read(chd, hunk, mem) == CHDERR_NONE;
			lock.lock();
			if (ok)
				slot->ready = true;
			else
			{
				slot->hunk = NoHunk;
				if (hunk == urgent)
					failed = true;
				else if (windowOf(hunk) >= 0)
					next[windowOf(hunk)] = NoHunk;	// a bad hunk ahead: no more on that stream until its next read
			}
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
		for (Slot& slot : slots)
			delete[] slot.mem;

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
	ahead = deadcast::device::h700() ? 16 : 1;
	streams = deadcast::device::h700() ? Streams : 1;
	// one slot more than the windows: the reader takes a decompressed one while the next is filled
	slots.resize(ahead * streams + 1);
	for (Slot& slot : slots)
		slot.mem = new u8[hunkbytes];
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
