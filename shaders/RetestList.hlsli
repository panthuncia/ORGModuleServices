// A two-phase cull's retest list: the first phase appends the entries it rejected on old depth, and the second phase runs one
// thread per entry from an indirect dispatch the appends grow. An entry packs an index and the face that rejected it, so one
// list serves every face of a view that culls several in one scan.
#ifndef ORG_RETEST_LIST_HLSLI
#define ORG_RETEST_LIST_HLSLI

// Bits 0-26 hold the index, 27-31 the face: 2^27 indices and 32 faces.
static const uint kRetestFaceShift = 27;
static const uint kRetestIndexMask = (1u << kRetestFaceShift) - 1u;

uint RetestPack(uint a_index, uint a_face) { return (a_index & kRetestIndexMask) | (a_face << kRetestFaceShift); }
uint RetestIndexOf(uint a_entry) { return a_entry & kRetestIndexMask; }
uint RetestFaceOf(uint a_entry) { return a_entry >> kRetestFaceShift; }

// Appends a_entry for every active lane, a wave at a time. a_count's word at a_countOffset is the list's length, which can pass
// a_capacity; entries past it are not stored. a_dispatch's x grows by a group per 64 stored entries, so the second phase's
// indirect dispatch covers the list. Returns false for a lane whose entry did not fit: its caller keeps the object instead.
bool RetestAppend(RWByteAddressBuffer a_count, uint a_countOffset, RWByteAddressBuffer a_list, uint a_capacity, RWByteAddressBuffer a_dispatch, uint a_entry)
{
	const uint entries = WaveActiveCountBits(true);
	uint base = 0;
	if (WaveIsFirstLane()) {
		a_count.InterlockedAdd(a_countOffset, entries, base);
		const uint stored = min(base + entries, a_capacity);
		const uint before = min(base, a_capacity);
		const uint groups = (stored + 63) / 64 - (before + 63) / 64;
		if (groups != 0) {
			uint previous;
			a_dispatch.InterlockedAdd(0, groups, previous);
		}
	}
	const uint at = WaveReadLaneFirst(base) + WavePrefixCountBits(true);
	if (at >= a_capacity)
		return false;
	a_list.Store(at * 4, a_entry);
	return true;
}

#endif  // ORG_RETEST_LIST_HLSLI
