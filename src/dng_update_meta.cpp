/*****************************************************************************/
// Copyright 2021 Adobe Systems Incorporated
// All Rights Reserved.
//
// NOTICE:	Adobe permits you to use, modify, and distribute this file in
// accordance with the terms of the Adobe license agreement accompanying it.
/*****************************************************************************/

#include "dng_update_meta.h"

#include "dng_assertions.h"
#include "dng_bottlenecks.h"
#include "dng_exif.h"
#include "dng_fingerprint.h"
#include "dng_host.h"
#include "dng_negative.h"
#include "dng_parse_utils.h"
#include "dng_safe_arithmetic.h"
#include "dng_stream.h"
#include "dng_tag_codes.h"
#include "dng_tag_types.h"
#include "dng_tag_values.h"
#include "dng_big_table.h"
#include "dng_memory.h"
#include "dng_utils.h"
#include "dng_xmp.h"

#include <algorithm>
#include <map>
#include <memory>
#include <new>
#include <set>
#include <utility>

/*****************************************************************************/

#define qLogDNGUpdateMetadata (qDNGDebug && 0)

static const uint32 kMaxUpdateBigTableEntries = 10000;
static const uint32 kMaxUpdateBigTableGroupFingerprints =
	kMaxUpdateBigTableEntries * 2;

#if qLogDNGUpdateMetadata
#include "cr_logging.h"
#endif

/*****************************************************************************/

class dng_file_updater;

/*****************************************************************************/

class dng_tag_updater
	{
	
	public:
	
		uint32 fTagCode	 = 0;
		uint32 fTagType	 = 0;
		uint64 fTagCount = 0;
		
		union
			{
			uint64 fTagValue64;
			uint32 fTagValue32 [2];
			uint16 fTagValue16 [4];
			uint8  fTagValue8  [8];
			};
			
		uint64 fTagOffset = 0;

		// CR-4209661 T-M4: False when an out-of-line value's declared
		// extent (offset and size) does not lie within the original file.
		// The read parser tolerates and skips some such tags, so they can
		// reach the updater. They may be removed or replaced, but their
		// declared range is never patched, reused, or zeroed.

		bool fExtentValid = true;
		
	public:
	
		dng_tag_updater ()
			{
			fTagValue64 = 0;
			}
			
		bool operator== (const dng_tag_updater &rhs) const
			{
			return fTagCode	   == rhs.fTagCode	&&
				   fTagType	   == rhs.fTagType	&&
				   fTagCount   == rhs.fTagCount &&
				   fTagValue64 == rhs.fTagValue64;
			}
			
		bool operator!= (const dng_tag_updater &rhs) const
			{
			return !(*this == rhs);
			}

		bool operator< (const dng_tag_updater &rhs) const
			{
			return fTagCode < rhs.fTagCode;
			}

		static uint64 ComputeTagSize (uint32 tagType,
									  uint64 tagCount)
			{

			uint32 tagTypeSize = TagTypeSize (tagType);

			if (tagTypeSize != 0 &&
				tagCount > ((uint64) -1) / tagTypeSize)
				{
				ThrowBadFormat ("Tag size too large");
				}
			
			return tagTypeSize * tagCount;

			}

		uint64 TagSize () const
			{
			return ComputeTagSize (fTagType, fTagCount);
			}
			
		bool PrepareToSet (dng_file_updater &updater,
						   uint32 tagType,
						   uint64 tagCount,
						   bool allowPatch);
	
		uint64 Get_uint64 (dng_file_updater &updater) const;
			
		bool GetArray_uint64 (dng_file_updater &updater,
							  std::vector<uint64> &values) const;
	
		bool GetArray_Fingerprint (dng_file_updater &updater,
								   std::vector<dng_fingerprint> &values) const;
	
	};

/*****************************************************************************/

class dng_ifd_updater
	{
	
	private:
	
		uint64 fThisOffset = 0;
		uint64 fNextOffset = 0;
		
		std::vector<dng_tag_updater> fTag;
		
	public:
	
		bool operator== (const dng_ifd_updater &rhs) const
			{
			return fThisOffset == rhs.fThisOffset &&
				   fNextOffset == rhs.fNextOffset &&
				   fTag		   == rhs.fTag;
			}

		bool operator!= (const dng_ifd_updater &rhs) const
			{
			return !(*this == rhs);
			}

		uint32 EntryCount () const
			{
			return (uint32) fTag.size ();
			}
			
		uint64 Offset () const
			{
			return fThisOffset;
			}
			
		void SetOffset (uint64 offset)
			{
			fThisOffset = offset;
			}
		
		uint32 ByteCount (dng_file_updater &updater) const;

		// CR-4208475 U-C3: Bytes the directory occupies in the file.
		// ByteCount is zero for an empty directory, which writes nothing, but
		// an empty directory read from the file still occupies its count and
		// next-IFD fields. Zero when the directory has no offset.

		uint64 DiskByteCount (dng_file_updater &updater) const;
			
		bool HasTag (uint32 tagCode) const;
		
		const dng_tag_updater & ExistingTag (uint32 tagCode) const;
		
		dng_tag_updater & RequiredTag (uint32 tagCode);
		
		void DeleteTag (dng_file_updater &updater,
						uint32 tagCode);
		
		void UpdateTag (dng_file_updater &updater,
						uint32 tagCode,
						uint32 tagType,
						uint64 tagCount,
						const void *tagData,
						bool remove = false,
						bool allowPatch = true);
		
		void UpdateByteTag (dng_file_updater &updater,
							uint32 tagCode,
							uint8 value,
							bool remove = false)
			{
			
			UpdateTag (updater,
					   tagCode,
					   ttByte,
					   1,
					   &value,
					   remove);
			
			}

		void UpdateShortTag (dng_file_updater &updater,
							 uint32 tagCode,
							 uint16 value,
							 bool remove = false)
			{
			
			UpdateTag (updater,
					   tagCode,
					   ttShort,
					   1,
					   &value,
					   remove);
			
			}

		void UpdateRationalTag (dng_file_updater &updater,
								uint32 tagCode,
								const dng_urational &value)
			{
			
			UpdateTag (updater,
					   tagCode,
					   ttRational,
					   1,
					   &value,
					   !value.IsValid ());
			
			}

		void UpdateStringTag (dng_file_updater &updater,
							  uint32 tagCode,
							  const dng_string &s,
							  bool removeIfEmpty = true)
			{
			
			UpdateTag (updater,
					   tagCode,
					   ttAscii,
					   s.Length () + 1,
					   s.Get (),
					   removeIfEmpty && s.IsEmpty ());
			
			}
		
		void UpdateDualStringTag (dng_file_updater &updater,
								  uint32 tagCode,
								  const dng_string &s1,
								  const dng_string &s2);
		
		void UpdateEncodedTextTag (dng_file_updater &updater,
								   uint32 tagCode,
								   const dng_string &s);
		
		void UpdateVersionTag (dng_file_updater &updater,
							   uint32 tagCode,
							   uint32 tagType,
							   uint32 version,
							   bool removeIfZero = true);
			
		void UpdateDateTimeTag (dng_file_updater &updater,
								uint32 tagCode,
								const dng_date_time_info &info);
			
		void UpdateOffsetTimeTag (dng_file_updater &updater,
								  uint32 tagCode,
								  const dng_date_time_info &info);
			
		void Parse (dng_file_updater &updater);
		
		void SortTags ();
	
		void Write (dng_file_updater &updater) const;
		
		void ParseBigTableIndex (dng_file_updater &updater,
								 dng_big_table_index &bigTableIndex) const;
		
		void WriteBigTableIndex (dng_file_updater &updater,
								 dng_big_table_index &bigTableIndex);
								 
		void ParseBigTableGroupIndex (dng_file_updater &updater,
									  dng_big_table_group_index &index) const;
		
		void WriteBigTableGroupIndex (dng_file_updater &updater,
									  const dng_big_table_group_index &index);
								 
		bool MoveTagToIFD (dng_ifd_updater &dstIFD,
						   uint32 tagCode);

		void UpdateAdobeData (dng_file_updater &updater,
							  const dng_fingerprint &iptcDigest);

		// CR-4207190: Read-only view of the parsed entries, used to find the
		// file extents that this IFD and its out-of-line values occupy.

		const std::vector<dng_tag_updater> & Tags () const
			{
			return fTag;
			}

		// CR-4207190: True when the big table index tags are absent, or when
		// every entry they declare was parsed into bigTableIndex (no invalid
		// or duplicate entries). Pruning is skipped otherwise, so a partially
		// readable index can never cause tables to be dropped.

		bool BigTableIndexIsComplete (const dng_big_table_index &bigTableIndex) const;

		bool BigTableGroupIndexIsComplete (const dng_big_table_group_index &index) const;

	};
	
/*****************************************************************************/

class dng_file_updater
	{
	
	private:
	
		dng_host & fHost;
	
		dng_stream & fStream;
		
		bool fTruncateOnFailure;
		
		uint64 fTruncateToLength;
		
		bool fBigTIFF = false;
		
		bool fIsDNG = false;
		
		dng_ifd_updater fIFD0_new;
		dng_ifd_updater fIFD0_old;
		
		dng_ifd_updater fEXIF_new;
		dng_ifd_updater fEXIF_old;
		
		dng_ifd_updater fGPS_new;
		dng_ifd_updater fGPS_old;
		
		class zero_range
			{
			
			public:
			
				uint64 fOffset = 0;
				uint64 fCount  = 0;
				
			public:
			
				bool operator< (const zero_range &rsh) const
					{
					return fOffset < rsh.fOffset;
					}
					
			};
			
		std::vector<zero_range> fZeroRanges;

		// CR-4207190: When nonzero, appends are written at this offset (inside
		// space that is already dead) instead of at the end of the file, and
		// the cursor advances past each append. Used only by tail compaction.

		uint64 fAppendCursor = 0;

		// CR-4207190: When true, a changed IFD is always appended and the
		// update commits only when the header (or IFD0) points at the new
		// copy, instead of rewriting a smaller IFD in place, where an
		// interrupted write would leave the file pointing at a torn IFD.

		bool fAppendChangedIFDs = false;

		// CR-4208475 U-C3: The file storage IFD0, EXIF, and GPS used when
		// parsed (their directories and out-of-line values), as sorted
		// starts and ends of half-open ranges, so overlaps are counted by
		// binary search. Storage two of them share must not be patched or
		// rewritten in place, since the other still reads it.

		std::vector<uint64> fOriginalStarts;
		std::vector<uint64> fOriginalEnds;

		// CR-4208475 U-C3: On pruning saves, the storage that other owners
		// in the file use (everything a reader can reach outside IFD0, EXIF,
		// and GPS), as sorted, non-overlapping (offset, count) ranges; null
		// otherwise. Non-owning: see SetExternalRanges.

		const std::vector<std::pair<uint64, uint64> > *fExternalRanges = nullptr;

		// CR-4208475 U-C3: Makes every changed directory append (see
		// fAppendChangedIFDs) when any original IFD0, EXIF, or GPS
		// directory shares storage.

		void AppendDirectoriesIfShared ();
		
	public:
	
		dng_file_updater (dng_host &host,
						  dng_stream &stream);
			
		~dng_file_updater ();
		
		dng_host & Host ()
			{
			return fHost;
			}
			
		dng_stream & Stream ()
			{
			return fStream;
			}
			
		bool BigTIFF () const
			{
			return fBigTIFF;
			}
			
		bool IsDNG () const
			{
			return fIsDNG;
			}
			
		uint32 InlineLimit () const
			{
			return fBigTIFF ? 8 : 4;
			}
			
		dng_ifd_updater & IFD0 ()
			{
			return fIFD0_new;
			}
			
		dng_ifd_updater & EXIF ()
			{
			return fEXIF_new;
			}
			
		dng_ifd_updater & GPS ()
			{
			return fGPS_new;
			}
			
		void ParseHeader ();
		
		void PrepareToAppend (uint64 count);
		
		void MoveIFD0toEXIF (uint32 tagCode);
		
		void MoveEXIFtoIFD0 (uint32 tagCode);
		
		void UpdateEXIF (dng_exif &exif);
		
		bool UpdateIFD (dng_ifd_updater &ifd_new,
						const dng_ifd_updater &ifd_old);
		
		void UpdateHeader ();
		
		void AddZeroRange (uint64 offset,
						   uint64 count);
			
		void ApplyZeroRanges ();

		// CR-4207190: Tail compaction support.

		void SetAppendCursor (uint64 offset)
			{
			fAppendCursor = offset;
			}

		// Writes the IFD at the next append position and records its offset.

		void WriteIFDAtAppendPosition (dng_ifd_updater &ifd);

		// Points the file header at IFD0's current offset.

		void WriteIFD0OffsetToHeader ();

		void DisableTruncateOnFailure ()
			{
			fTruncateOnFailure = false;
			}

		void SetAppendChangedIFDs (bool append)
			{
			fAppendChangedIFDs = append;
			}

		// CR-4208475 U-C3: True when [offset, offset + count), the original
		// storage of one directory or value, overlaps the original storage
		// of another directory or value of IFD0, EXIF, or GPS, or any range
		// set by SetExternalRanges.

		bool SharesOriginalStorage (uint64 offset,
									uint64 count) const;

		// CR-4208475 U-C3: Treats ranges that other owners in the file use
		// as shared storage too, so values that overlap them are replaced
		// rather than patched, and a directory that overlaps them makes
		// every changed directory append. ranges must be sorted by offset,
		// must not overlap, and must outlive this updater. Call after
		// ParseHeader.

		void SetExternalRanges
			(const std::vector<std::pair<uint64, uint64> > &ranges);

		// Drops pending zero ranges that overlap live (offset, count) ranges,
		// which must be sorted by offset and non-overlapping. Those bytes are
		// still referenced from elsewhere, so they are left in place.

		void DropZeroRangesOverlapping
			(const std::vector<std::pair<uint64, uint64> > &live);

		// Copies the ranges zeroed by ApplyZeroRanges (offset, count).

		void CopyZeroRanges (std::vector<std::pair<uint64, uint64> > &ranges) const;
		
	};
	
/*****************************************************************************/

bool dng_tag_updater::PrepareToSet (dng_file_updater &updater,
									uint32 tagType,
									uint64 tagCount,
									bool allowPatch)
	{
	
	bool isBigTIFF = updater.BigTIFF ();
	
	uint32 inlineLimit = updater.InlineLimit ();
	
	uint64 oldSize = TagSize ();
	uint64 newSize = ComputeTagSize (tagType, tagCount);
	
	bool wasInline = (oldSize <= inlineLimit);
	bool canInline = (newSize <= inlineLimit);
	
	if (canInline)
		{
		
		if (!wasInline)
			{

			if (fExtentValid)
				{
			
				DNG_REQUIRE (fTagOffset, "Expected fTagOffset");
			
				updater.AddZeroRange (fTagOffset, oldSize);

				}
			
			fTagOffset = 0;
			
			}

		fExtentValid = true;
		
		fTagValue64 = 0;
		
		}
		
	else
		{
		
		// CR-4208475 U-C3: Patching storage that another directory or value
		// also uses would change that one too, so replace the value instead;
		// the old storage is then kept while anything still uses it.

		if (allowPatch			   &&
			fExtentValid		   &&
			fTagType  == tagType   &&
			fTagCount == tagCount  &&
			!updater.SharesOriginalStorage (fTagOffset, oldSize))
			{
			
			DNG_REQUIRE (fTagOffset, "Expected fTagOffset");
			
			updater.Stream ().SetWritePosition (fTagOffset);
			
			}
			
		else
			{
			
			if (!wasInline && fExtentValid)
				{
				
				DNG_REQUIRE (fTagOffset, "Expected fTagOffset");
				
				updater.AddZeroRange (fTagOffset,
									  oldSize);

				}
			
			updater.PrepareToAppend (newSize);
			
			fTagOffset = updater.Stream ().Position ();

			fExtentValid = true;
			
			if (isBigTIFF)
				{
				fTagValue64 = fTagOffset;
				}
			else
				{
				fTagValue32 [0] = (uint32) fTagOffset;
				fTagValue32 [1] = 0;
				}
		
			}
		
		}
		
	fTagType  = tagType;
	fTagCount = tagCount;
		
	return canInline;
	
	}
			
/*****************************************************************************/

uint64 dng_tag_updater::Get_uint64 (dng_file_updater &updater) const
	{

	// CR-4208475 J-M2: scalar IFD pointers must not materialize an
	// attacker-sized declared array. A zero-count tag is treated as absent
	// (preserving the prior lenient behavior of returning 0 so the caller
	// skips it); any present value reads only the first element directly,
	// without reserving or reading the full declared count.

	if (fTagCount == 0)
		{
		return 0;
		}

	if (TagSize () <= updater.InlineLimit ())
		{

		dng_stream tempStream (fTagValue8, updater.InlineLimit ());

		tempStream.SetSwapBytes (false);

		return tempStream.TagValue_uint64 (fTagType);

		}

	DNG_REQUIRE (fTagOffset, "Expected fTagOffset");

	updater.Stream ().SetReadPosition (fTagOffset);

	return updater.Stream ().TagValue_uint64 (fTagType);

	}
			
/*****************************************************************************/

bool dng_tag_updater::GetArray_uint64 (dng_file_updater &updater,
									   std::vector<uint64> &values) const
	{
	
	values.clear ();
	
	if (fTagCount >= 1)
		{
		
		if (fTagCount > 0xFFFFFFFFu)
			{
			ThrowBadFormat ("Tag count too large");
			}

		uint32 count32 = (uint32) fTagCount;

		if ((fTagCode == tcBigTableOffsets ||
			 fTagCode == tcBigTableByteCounts) &&
			count32 > kMaxUpdateBigTableEntries)
			{
			ThrowBadFormat ("Too many BigTable entries");
			}

		values.reserve (count32);
		
		if (TagSize () <= updater.InlineLimit ())
			{
			
			dng_stream tempStream (fTagValue8, updater.InlineLimit ());
			
			tempStream.SetSwapBytes (false);
		
			for (uint32 j = 0; j < count32; j++)
				{
				
				values.push_back (tempStream.TagValue_uint64 (fTagType));
				
				}
				
			}
			
		else
			{
			
			DNG_REQUIRE (fTagOffset, "Expected fTagOffset");
		
			updater.Stream ().SetReadPosition (fTagOffset);

			for (uint32 j = 0; j < count32; j++)
				{
				
				values.push_back (updater.Stream ().TagValue_uint64 (fTagType));
				
				}
				
			}
			
		return true;
		
		}
	
	return false;
	
	}
	
/*****************************************************************************/

bool dng_tag_updater::GetArray_Fingerprint (dng_file_updater &updater,
											std::vector<dng_fingerprint> &values) const
	{
	
	values.clear ();
	
	if (fTagType == ttByte && fTagCount >= 16)
		{
		
		uint64 count64 = fTagCount >> 4;

		if (count64 > 0xFFFFFFFFu)
			{
			ThrowBadFormat ("Fingerprint tag count too large");
			}

		uint32 count = (uint32) count64;

		uint32 maxCount = kMaxUpdateBigTableEntries;

		if (fTagCode == tcBigTableGroupIndex)
			{
			maxCount = kMaxUpdateBigTableGroupFingerprints;
			}

		if ((fTagCode == tcBigTableDigests ||
			 fTagCode == tcBigTableGroupIndex) &&
			count > maxCount)
			{
			ThrowBadFormat ("Too many BigTable entries");
			}
		
		values.reserve (count);
		
		updater.Stream ().SetReadPosition (fTagOffset);

		for (uint32 j = 0; j < count; j++)
			{
			
			dng_fingerprint fingerprint;
		
			updater.Stream ().Get (fingerprint);
			
			values.push_back (fingerprint);
			
			}
			
		return true;
		
		}
	
	return false;
	
	}
	
/*****************************************************************************/

void dng_ifd_updater::Parse (dng_file_updater &updater)
	{
	
	bool isBigTIFF = updater.BigTIFF ();

	uint32 inlineLimit = isBigTIFF ? 8 : 4;
	
	dng_stream &stream (updater.Stream ());

	fThisOffset = stream.Position ();
	
	uint64 entryCount = isBigTIFF ? stream.Get_uint64 ()
								  : stream.Get_uint16 ();
								  
	if (entryCount > 0xFFFF)
		{
		ThrowBadFormat ();
		}
	
	fTag.reserve (entryCount);

	// CR-4209661 T-M4: Parsing happens before any update writes, so this is
	// the original file length.

	const uint64 streamLength = stream.Length ();
	
	for (uint64 j = 0; j < entryCount; j++)
		{
		
		dng_tag_updater tag;
		
		tag.fTagCode  = stream.Get_uint16 ();
		tag.fTagType  = stream.Get_uint16 ();
		
		tag.fTagCount = isBigTIFF ? stream.Get_uint64 ()
								  : stream.Get_uint32 ();
		
		uint32 tagTypeSize = TagTypeSize (tag.fTagType);
		
		uint64 tagSize = tag.TagSize ();
		
		if (tagSize > inlineLimit)
			{
			
			if (isBigTIFF)
				{
				tag.fTagValue64 = stream.Get_uint64 ();
				tag.fTagOffset	= tag.fTagValue64;
				}
			else
				{
				tag.fTagValue32 [0] = stream.Get_uint32 ();
				tag.fTagOffset		= tag.fTagValue32 [0];
				}

			tag.fExtentValid = (tag.fTagOffset != 0				&&
								tag.fTagOffset <= streamLength	&&
								tagSize <= streamLength - tag.fTagOffset);
			
			}
			
		else
			{
			
			tag.fTagOffset = stream.Position ();

			// CR-4208475 U-C1: Only BigTIFF has an eight-byte value field.
			// A Classic TIFF entry of an eight-byte type fits inline only
			// with count zero, and its four-byte field is kept as raw
			// bytes; reading eight took the next entry's first four.
			
			if (isBigTIFF && tagTypeSize == 8)
				{
				tag.fTagValue64 = stream.Get_uint64 ();
				}
				
			else if (tagTypeSize == 4)
				{
				
				for (uint32 k = 0; k < inlineLimit >> 2; k++)
					{
					tag.fTagValue32 [k] = stream.Get_uint32 ();
					}
					
				}
				
			else if (tagTypeSize == 2)
				{
				
				for (uint32 k = 0; k < inlineLimit >> 1; k++)
					{
					tag.fTagValue16 [k] = stream.Get_uint16 ();
					}
					
				}
				
			else
				{
				
				for (uint32 k = 0; k < inlineLimit; k++)
					{
					tag.fTagValue8 [k] = stream.Get_uint8 ();
					}
					
				}
				
			}
		
		fTag.push_back (tag);
			
		}
		
	fNextOffset = isBigTIFF ? stream.Get_uint64 ()
							: stream.Get_uint32 ();
	
	}

/*****************************************************************************/

uint32 dng_ifd_updater::ByteCount (dng_file_updater &updater) const
	{
	
	if (EntryCount () == 0)
		{
		return 0;
		}

	const uint32 entryBytes = SafeUint32Mult (EntryCount (),
											  updater.BigTIFF () ? 20u : 12u);

	return SafeUint32Add (entryBytes,
						  updater.BigTIFF () ? 16u : 6u);

	}

/*****************************************************************************/

uint64 dng_ifd_updater::DiskByteCount (dng_file_updater &updater) const
	{

	if (fThisOffset == 0)
		{
		return 0;
		}

	if (EntryCount () != 0)
		{
		return ByteCount (updater);
		}

	return updater.BigTIFF () ? 16 : 6;

	}

/*****************************************************************************/

bool dng_ifd_updater::HasTag (uint32 tagCode) const
	{
	
	for (size_t j = 0; j < fTag.size (); j++)
		{
		
		if (fTag [j] . fTagCode == tagCode)
			{
			return true;
			}
			
		}
	
	return false;
		
	}
	
/*****************************************************************************/

const dng_tag_updater & dng_ifd_updater::ExistingTag (uint32 tagCode) const
	{
	
	for (size_t j = 0; j < fTag.size (); j++)
		{
		
		if (fTag [j] . fTagCode == tagCode)
			{
			return fTag [j];
			}
			
		}
		
	DNG_REPORT ("Unexpected missing tag");
	
	static dng_tag_updater dummy;
	
	return dummy;
	
	}
	
/*****************************************************************************/

dng_tag_updater & dng_ifd_updater::RequiredTag (uint32 tagCode)
	{
	
	for (size_t j = 0; j < fTag.size (); j++)
		{
		
		if (fTag [j] . fTagCode == tagCode)
			{
			return fTag [j];
			}
			
		}
		
	dng_tag_updater tag;
	
	tag.fTagCode = tagCode;
	
	fTag.push_back (tag);
	
	return fTag [fTag.size () - 1];
	
	}
		
/*****************************************************************************/

void dng_ifd_updater::DeleteTag (dng_file_updater &updater,
								 uint32 tagCode)
	{
	
	#if qLogDNGUpdateMetadata
	
	const char *tagName = LookupTagCode (tagCode <= 31 ? tcGPSInfo : 0, tagCode);
	
	#endif
			
	for (size_t j = 0; j < fTag.size (); j++)
		{
		
		dng_tag_updater &tag = fTag [j];
		
		if (tag.fTagCode == tagCode)
			{
			
			#if qLogDNGUpdateMetadata
			
			LogPrint ("DNGUpdateMetadata: Deleting tag %s, size = %llu, offset = %llu\n",
					  tagName,
					  (unsigned long long)tag.TagSize (),
					  (unsigned long long)tag.fTagOffset);
				
			#endif

			if (tag.TagSize () > updater.InlineLimit () &&
				tag.fExtentValid)
				{
				
				DNG_REQUIRE (tag.fTagOffset, "Expected fTagOffset");
				
				updater.AddZeroRange (tag.fTagOffset, tag.TagSize ());
				
				}
				
			fTag.erase (fTag.begin () + j);
			
			return;
			
			}
			
		}
	
	}
		
/*****************************************************************************/

void dng_ifd_updater::UpdateTag (dng_file_updater &updater,
								 uint32 tagCode,
								 uint32 tagType,
								 uint64 tagCount,
								 const void *tagData,
								 bool remove,
								 bool allowPatch)
	{
	
	#if qLogDNGUpdateMetadata
	
	const char *tagName = LookupTagCode (tagCode <= 31 ? tcGPSInfo : 0, tagCode);
	
	#endif
			
	if (remove)
		{
		
		if (HasTag (tagCode))
			{
		
			DeleteTag (updater, tagCode);
			
			}
			
		return;
		
		}
		
	uint32 byteSwapWidth = TagTypeSize (tagType);
	
	if (tagType == ttRational  ||
		tagType == ttSRational ||
		tagType == ttComplex)
		{
		
		// These types are pairs of values.
		
		byteSwapWidth = byteSwapWidth >> 1;
		
		}
		
	if (tagCode == tcIPTC_NAA && tagType == ttLong)
		{
		
		// Kludge: The IPTC uses type ttLong to store byte data,
		// but does not byte do correct byte swapping and actually
		// treats the data as type ttByte.
		
		byteSwapWidth = 1;
		
		}
		
	if (HasTag (tagCode))
		{
		
		dng_tag_updater &oldTag (RequiredTag (tagCode));
		
		// CR-4209661 T-M4: An out-of-line value whose declared extent is
		// outside the original file is never compared or patched in place;
		// it is replaced below instead.

		if (oldTag.fTagType	 == tagType &&
			oldTag.fTagCount == tagCount &&
			(oldTag.fExtentValid ||
			 oldTag.TagSize () <= updater.InlineLimit ()))
			{
			
			bool dirty = false;
			
			uint64 tagSize = oldTag.TagSize ();
			
			if (tagSize <= updater.InlineLimit ())
				{
				
				switch (byteSwapWidth)
					{
					
					case 1:
						{
						
						const uint8 *newData8 = (const uint8 *) tagData;
						
						for (uint64 j = 0; j < tagSize; j++)
							{
							
							if (oldTag.fTagValue8 [j] != newData8 [j])
								{
								oldTag.fTagValue8 [j] = newData8 [j];
								dirty = true;
								}
							
							}
							
						break;
						
						}

					case 2:
						{
						
						const uint16 *newData16 = (const uint16 *) tagData;
						
						for (uint64 j = 0; j < (tagSize >> 1); j++)
							{
							
							if (oldTag.fTagValue16 [j] != newData16 [j])
								{
								oldTag.fTagValue16 [j] = newData16 [j];
								dirty = true;
								}
							
							}
							
						break;
						
						}

					case 4:
						{
						
						const uint32 *newData32 = (const uint32 *) tagData;
						
						for (uint64 j = 0; j < (tagSize >> 2); j++)
							{
							
							if (oldTag.fTagValue32 [j] != newData32 [j])
								{
								oldTag.fTagValue32 [j] = newData32 [j];
								dirty = true;
								}
							
							}
							
						break;
						
						}

					case 8:
						{
						
						const uint64 *newData64 = (const uint64 *) tagData;
						
						if (oldTag.fTagValue64 != newData64 [0])
							{
							oldTag.fTagValue64 = newData64 [0];
							dirty = true;
							}
							
						break;
						
						}
						
					default:
						ThrowProgramError ();

					}
					
				#if qLogDNGUpdateMetadata
				
				if (dirty)
					{
					
					LogPrint ("DNGUpdateMetadata: Inline tag %s updated\n",
							  tagName);
							 
					}
					
				#endif
				
				return;
				
				}
				
			else
				{
				
				DNG_REQUIRE (oldTag.fTagOffset, "Expected fTagOffset");
				
				updater.Stream ().SetReadPosition (oldTag.fTagOffset);
				
				switch (byteSwapWidth)
					{
					
					case 1:
						{
						
						const uint8 *newData8 = (const uint8 *) tagData;
						
						for (uint64 j = 0; j < tagSize; j++)
							{
							
							if (updater.Stream ().Get_uint8 () != newData8 [j])
								{
								dirty = true;
								break;
								}
							
							}
							
						break;
						
						}

					case 2:
						{
						
						const uint16 *newData16 = (const uint16 *) tagData;
						
						for (uint64 j = 0; j < (tagSize >> 1); j++)
							{
							
							if (updater.Stream ().Get_uint16 () != newData16 [j])
								{
								dirty = true;
								break;
								}
							
							}
							
						break;
						
						}

					case 4:
						{
						
						const uint32 *newData32 = (const uint32 *) tagData;
						
						for (uint64 j = 0; j < (tagSize >> 2); j++)
							{
							
							if (updater.Stream ().Get_uint32 () != newData32 [j])
								{
								dirty = true;
								break;
								}
							
							}
							
						break;
						
						}

					case 8:
						{
						
						const uint64 *newData64 = (const uint64 *) tagData;
						
						for (uint64 j = 0; j < (tagSize >> 3); j++)
							{
							
							if (updater.Stream ().Get_uint64 () != newData64 [j])
								{
								dirty = true;
								break;
								}
							
							}
							
						break;
						
						}
						
					default:
						ThrowProgramError ();

					}
				
				}
				
			if (!dirty)
				{
				
				return;
				
				}

			// CR-4208475 U-C3: As in PrepareToSet, never patch storage that
			// another directory or value also uses.
				
			if (allowPatch &&
				!updater.SharesOriginalStorage (oldTag.fTagOffset, tagSize))
				{
				
				#if qLogDNGUpdateMetadata
				
				LogPrint ("DNGUpdateMetadata: Patching existing tag %s\n",
						  tagName);
					
				#endif

				updater.Stream ().SetWritePosition (oldTag.fTagOffset);
				
				switch (byteSwapWidth)
					{
					
					case 1:
						{
						
						const uint8 *newData8 = (const uint8 *) tagData;
						
						for (uint64 j = 0; j < tagSize; j++)
							{
							updater.Stream ().Put_uint8 (newData8 [j]);
							}
							
						break;
						
						}

					case 2:
						{
						
						const uint16 *newData16 = (const uint16 *) tagData;
						
						for (uint64 j = 0; j < (tagSize >> 1); j++)
							{
							updater.Stream ().Put_uint16 (newData16 [j]);
							}
							
						break;
						
						}

					case 4:
						{
						
						const uint32 *newData32 = (const uint32 *) tagData;
						
						for (uint64 j = 0; j < (tagSize >> 2); j++)
							{
							updater.Stream ().Put_uint32 (newData32 [j]);
							}
							
						break;
						
						}

					case 8:
						{
						
						const uint64 *newData64 = (const uint64 *) tagData;
						
						for (uint64 j = 0; j < (tagSize >> 3); j++)
							{
							updater.Stream ().Put_uint64 (newData64 [j]);
							}
							
						break;
						
						}
						
					default:
						ThrowProgramError ();

					}

				return;
			
				}
								
			}
			
		DeleteTag (updater, tagCode);
		
		}
		
	// Add new tag.
	
	dng_tag_updater &newTag (RequiredTag (tagCode));
	
	if (newTag.PrepareToSet (updater,
							 tagType,
							 tagCount,
							 false))
		{
		
		uint64 tagSize = newTag.TagSize ();
		
		switch (byteSwapWidth)
			{
			
			case 1:
				{
				
				const uint8 *newData8 = (const uint8 *) tagData;
				
				for (uint64 j = 0; j < tagSize; j++)
					{
					newTag.fTagValue8 [j] = newData8 [j];
					}
					
				break;
				
				}

			case 2:
				{
				
				const uint16 *newData16 = (const uint16 *) tagData;
				
				for (uint64 j = 0; j < (tagSize >> 1); j++)
					{
					newTag.fTagValue16 [j] = newData16 [j];
					}
					
				break;
				
				}

			case 4:
				{
				
				const uint32 *newData32 = (const uint32 *) tagData;
				
				for (uint64 j = 0; j < (tagSize >> 2); j++)
					{
					newTag.fTagValue32 [j] = newData32 [j];
					}
					
				break;
				
				}

			case 8:
				{
				
				const uint64 *newData64 = (const uint64 *) tagData;
				
				newTag.fTagValue64 = newData64 [0];
					
				break;
				
				}
				
			default:
				ThrowProgramError ();

			}
		
		}
		
	else
		{
		
		uint64 tagSize = newTag.TagSize ();
		
		switch (byteSwapWidth)
			{
			
			case 1:
				{
				
				if (tagSize > 0xFFFFFFFF)
					{
					ThrowProgramError ();
					}
				
				updater.Stream ().Put (tagData, (uint32) tagSize);
									
				break;
				
				}

			case 2:
				{
				
				const uint16 *newData16 = (const uint16 *) tagData;
				
				for (uint64 j = 0; j < (tagSize >> 1); j++)
					{
					updater.Stream ().Put_uint16 (newData16 [j]);
					}
					
				break;
				
				}

			case 4:
				{
				
				const uint32 *newData32 = (const uint32 *) tagData;
				
				for (uint64 j = 0; j < (tagSize >> 2); j++)
					{
					updater.Stream ().Put_uint32 (newData32 [j]);
					}
					
				break;
				
				}

			case 8:
				{
				
				const uint64 *newData64 = (const uint64 *) tagData;
				
				for (uint64 j = 0; j < (tagSize >> 3); j++)
					{
					updater.Stream ().Put_uint64 (newData64 [j]);
					}
					
				break;
				
				}
				
			default:
				ThrowProgramError ();

			}
		
		}
		
	#if qLogDNGUpdateMetadata
	
	LogPrint ("DNGUpdateMetadata: Adding tag %s, size = %llu\n",
			  tagName,
			  (unsigned long long) newTag.TagSize ());
		
	#endif

	}

/*****************************************************************************/

void dng_ifd_updater::UpdateDualStringTag (dng_file_updater &updater,
										   uint32 tagCode,
										   const dng_string &s1,
										   const dng_string &s2)
	{
	
	if (s2.IsEmpty ())
		{
		
		UpdateStringTag (updater,
						 tagCode,
						 s1);
						 
		}
		
	else
		{
	
		uint32 tagCount =
			SafeUint32Add (SafeUint32Add (s1.Length (),
										  s2.Length ()),
						   2);
		
		dng_memory_data buffer (tagCount);
								
		memcpy (buffer.Buffer_char (),
				s1.Get (),
				s1.Length () + 1);
							
		memcpy (buffer.Buffer_char () + s1.Length () + 1,
				s2.Get (),
				s2.Length () + 1);
				
		UpdateTag (updater,
				   tagCode,
				   ttAscii,
				   tagCount,
				   buffer.Buffer_char ());
				   
		}
	
	}

/*****************************************************************************/

void dng_ifd_updater::UpdateEncodedTextTag (dng_file_updater &updater,
											uint32 tagCode,
											const dng_string &s)
	{
	
	if (s.IsEmpty ())
		{
		
		DeleteTag (updater, tagCode);
		
		}
		
	else if (s.IsASCII ())
		{
		
		uint32 tagCount = SafeUint32Add (8, s.Length ());
		
		dng_memory_data buffer (tagCount);
		
		memcpy (buffer.Buffer_char (),
				"ASCII\000\000\000",
				8);
		
		memcpy (buffer.Buffer_char () + 8,
				s.Get (),
				s.Length ());
		
		UpdateTag (updater,
				   tagCode,
				   ttUndefined,
				   tagCount,
				   buffer.Buffer ());
		
		}
		
	else
		{
		
		dng_memory_data utf16;
		
		uint32 utf16_length = s.Get_UTF16 (utf16);
		
		uint32 tagCount =
			SafeUint32Add (8,
						   SafeUint32Mult (utf16_length, 2));
		
		if (updater.Stream ().SwapBytes ())
			{
			
			DoSwapBytes16 (utf16.Buffer_uint16 (),
						   utf16_length);
	
			}
			
		dng_memory_data buffer (tagCount);
		
		memcpy (buffer.Buffer_char (),
				"UNICODE\000",
				8);
		
		memcpy (buffer.Buffer_char () + 8,
				utf16.Buffer_char (),
				utf16_length * 2);

		UpdateTag (updater,
				   tagCode,
				   ttUndefined,
				   tagCount,
				   buffer.Buffer ());
		
		}
	
	}

/*****************************************************************************/

void dng_ifd_updater::UpdateVersionTag (dng_file_updater &updater,
										uint32 tagCode,
										uint32 tagType,
										uint32 version,
										bool removeIfZero)
	{
	
	uint8 b [4];
	
	b [0] = (uint8) (version >> 24);
	b [1] = (uint8) (version >> 16);
	b [2] = (uint8) (version >>	 8);
	b [3] = (uint8) (version	  );
	
	UpdateTag (updater,
			   tagCode,
			   tagType,
			   4,
			   b,
			   removeIfZero && version == 0);
	
	}

/*****************************************************************************/

void dng_ifd_updater::UpdateDateTimeTag (dng_file_updater &updater,
										 uint32 tagCode,
										 const dng_date_time_info &info)
	{
	
	const dng_date_time &dt (info.DateTime ());
	
	if (dt.IsValid ())
		{
		
		char buffer [20];
		
		snprintf (buffer,
				  20,
				  "%04d:%02d:%02d %02d:%02d:%02d",
				  (int) dt.fYear,
				  (int) dt.fMonth,
				  (int) dt.fDay,
				  (int) dt.fHour,
				  (int) dt.fMinute,
				  (int) dt.fSecond);
				 
		UpdateTag (updater,
				   tagCode,
				   ttAscii,
				   20,
				   buffer);
		
		}
		
	else
		{
		
		DeleteTag (updater, tagCode);
		
		}
	
	}
			
/*****************************************************************************/

void dng_ifd_updater::UpdateOffsetTimeTag (dng_file_updater &updater,
										   uint32 tagCode,
										   const dng_date_time_info &info)
	{
	
	if (info.DateTime ().IsValid () &&
		info.TimeZone ().IsValid ())
		{
		
		UpdateStringTag (updater,
						 tagCode,
						 info.OffsetTime ());

		}
		
	else
		{
		
		DeleteTag (updater, tagCode);
		
		}
	
	}
			
/*****************************************************************************/

void dng_ifd_updater::SortTags ()
	{
	
	if (fTag.size () > 1)
		{
	
		std::stable_sort (fTag.begin (), fTag.end ());
		
		}
	
	}
	
/*****************************************************************************/

void dng_ifd_updater::Write (dng_file_updater &updater) const
	{
	
	bool isBigTIFF = updater.BigTIFF ();

	uint32 inlineLimit = isBigTIFF ? 8 : 4;
	
	dng_stream &stream (updater.Stream ());

	stream.SetWritePosition (fThisOffset);
	
	if (isBigTIFF)
		{
		stream.Put_uint64 (EntryCount ());
		}
	else
		{
		stream.Put_uint16 ((uint16) EntryCount ());
		}
	
	for (uint32 j = 0; j < EntryCount (); j++)
		{
		
		const dng_tag_updater &tag (fTag [j]);
		
		stream.Put_uint16 (tag.fTagCode);
		stream.Put_uint16 (tag.fTagType);
		
		if (isBigTIFF)
			{
			stream.Put_uint64 (tag.fTagCount);
			}
		else
			{
			stream.Put_uint32 ((uint32) tag.fTagCount);
			}
		
		uint32 tagTypeSize = TagTypeSize (tag.fTagType);
		
		uint64 tagSize = tag.TagSize ();
		
		if (tagSize > inlineLimit)
			{
			
			if (isBigTIFF)
				{
				stream.Put_uint64 (tag.fTagValue64);
				}
			else
				{
				stream.Put_uint32 (tag.fTagValue32 [0]);
				}
				
			}
			
		else
			{

			// CR-4208475 U-C1: As in Parse, write an eight-byte value only in
			// BigTIFF's eight-byte field.
			
			if (isBigTIFF && tagTypeSize == 8)
				{
				stream.Put_uint64 (tag.fTagValue64);
				}
				
			else if (tagTypeSize == 4)
				{
				
				for (uint32 k = 0; k < inlineLimit >> 2; k++)
					{
					stream.Put_uint32 (tag.fTagValue32 [k]);
					}
					
				}
				
			else if (tagTypeSize == 2)
				{
				
				for (uint32 k = 0; k < inlineLimit >> 1; k++)
					{
					stream.Put_uint16 (tag.fTagValue16 [k]);
					}
					
				}
				
			else
				{
				
				for (uint32 k = 0; k < inlineLimit; k++)
					{
					stream.Put_uint8 (tag.fTagValue8 [k]);
					}
					
				}
				
			}
				
		}
		
	if (isBigTIFF)
		{
		stream.Put_uint64 (fNextOffset);
		}
	else
		{
		stream.Put_uint32 ((uint32) fNextOffset);
		}
	
	}
		
/*****************************************************************************/

void dng_ifd_updater::ParseBigTableIndex (dng_file_updater &updater,
										  dng_big_table_index &bigTableIndex) const
	{
	
	if (HasTag (tcBigTableDigests	) &&
		HasTag (tcBigTableOffsets	) &&
		HasTag (tcBigTableByteCounts))
		{
		
		const dng_tag_updater &digestsTag = ExistingTag (tcBigTableDigests);
		const dng_tag_updater &offsetsTag = ExistingTag (tcBigTableOffsets);
		const dng_tag_updater &countsTag  = ExistingTag (tcBigTableByteCounts);
		
		std::vector<dng_fingerprint> digests;
		
		if (digestsTag.GetArray_Fingerprint (updater, digests))
			{
			
			uint64 existingCount = digests.size ();
			
			if (offsetsTag.fTagCount == existingCount &&
				countsTag .fTagCount == existingCount)
				{
			
				std::vector<uint64> offsets;
				std::vector<uint64> counts;
				
				if (offsetsTag.GetArray_uint64 (updater, offsets) &&
					countsTag .GetArray_uint64 (updater, counts ))
					{
			
					for (uint32 j = 0; j < existingCount; j++)
						{
						
						if (digests [j].IsValid () && offsets [j] && counts [j])
							{
							
							if (offsets [j] <= updater.Stream ().Length () &&
								counts [j] <= updater.Stream ().Length () - offsets [j] &&
								counts [j] <= uint64 (0xFFFFFFFF))
								{
							
								bigTableIndex.AddEntry (digests [j],
														(uint32) counts [j],
														offsets [j]);
														
								}
							
							}
						
						}
						
					}
				
				}
				
			}
			
		}
	
	}

/*****************************************************************************/

void dng_ifd_updater::WriteBigTableIndex (dng_file_updater &updater,
										  dng_big_table_index &bigTableIndex)
	{
				
	uint32 updatedCount = (uint32) bigTableIndex.Map ().size ();
		
	std::vector<dng_fingerprint> digests   (updatedCount);
	std::vector<uint64>			 offsets64 (updatedCount);
	std::vector<uint32>			 offsets32 (updatedCount);
	std::vector<uint32>			 counts	   (updatedCount);
	
	uint32 index = 0;
	
	for (auto it = bigTableIndex.Map ().cbegin ();
		 it != bigTableIndex.Map ().cend ();
		 ++it)
		{
		
		digests	  [index] = it->first;
		offsets64 [index] = it->second.fTableOffset;
		offsets32 [index] = (uint32) it->second.fTableOffset;
		counts	  [index] = it->second.fTableSize;
		
		index++;
		
		}
		
	UpdateTag (updater,
			   tcBigTableDigests,
			   ttByte,
			   16 * updatedCount,
			   digests.data (),
			   updatedCount == 0,
			   false);
			   
	if (updater.BigTIFF ())
		{
		
		UpdateTag (updater,
				   tcBigTableOffsets,
				   ttLong8,
				   updatedCount,
				   offsets64.data (),
				   updatedCount == 0,
				   false);

		}
		
	else
		{

		UpdateTag (updater,
				   tcBigTableOffsets,
				   ttLong,
				   updatedCount,
				   offsets32.data (),
				   updatedCount == 0,
				   false);

		}
		
	UpdateTag (updater,
			   tcBigTableByteCounts,
			   ttLong,
			   updatedCount,
			   counts.data (),
			   updatedCount == 0,
			   false);

	}

/*****************************************************************************/

void dng_ifd_updater::ParseBigTableGroupIndex (dng_file_updater &updater,
											   dng_big_table_group_index &index) const
	{
	
	if (HasTag (tcBigTableGroupIndex))
		{
		
		const dng_tag_updater &tag = ExistingTag (tcBigTableGroupIndex);
		
		std::vector<dng_fingerprint> digests;
		
		if (tag.GetArray_Fingerprint (updater, digests))
			{
			
			const uint32 existingCount = uint32 (digests.size ());

			// This value should always be even, because this tag holds pairs
			// of digests.

			if ((existingCount & uint64 (1)) != 0)
				return;

			const uint32 numGroups = existingCount >> 1;

			for (uint32 i = 0; i < numGroups; i++)
				{
				
				index.AddEntry (digests [2 * i    ],
								digests [2 * i + 1]);
				
				}
			
			}
			
		}
	
	}

/*****************************************************************************/

void dng_ifd_updater::WriteBigTableGroupIndex (dng_file_updater &updater,
											   const dng_big_table_group_index &index)
	{
	
	const uint32 updatedCount = (uint32) index.Map ().size ();
		
	std::vector<dng_fingerprint> digests;

	digests.reserve (SafeUint32Mult (updatedCount, 2));

	for (const auto &group : index.Map ())
		{
		digests.push_back (group.first);
		digests.push_back (group.second);
		}

	const uint64 tagCount = uint64 (digests.size () * 16);

	const void *data = (!digests.empty ()) ? (&digests [0]) : nullptr;

	const bool doRemove = (updatedCount == 0);
	
	UpdateTag (updater,
			   tcBigTableGroupIndex,
			   ttByte,
			   tagCount,	   
			   data,
			   doRemove,
			   false);
			   
	}

/*****************************************************************************/

bool dng_ifd_updater::BigTableIndexIsComplete
	(const dng_big_table_index &bigTableIndex) const
	{

	const bool hasDigests = HasTag (tcBigTableDigests	);
	const bool hasOffsets = HasTag (tcBigTableOffsets	);
	const bool hasCounts  = HasTag (tcBigTableByteCounts);

	if (!hasDigests && !hasOffsets && !hasCounts)
		return bigTableIndex.IsEmpty ();

	if (!hasDigests || !hasOffsets || !hasCounts)
		return false;

	const dng_tag_updater &digestsTag = ExistingTag (tcBigTableDigests);

	if (digestsTag.fTagCount % 16 != 0)
		return false;

	// ParseBigTableIndex skips invalid entries and the map collapses
	// duplicates, so a smaller map means some entry was not represented.

	return bigTableIndex.Map ().size () == digestsTag.fTagCount / 16;

	}

/*****************************************************************************/

bool dng_ifd_updater::BigTableGroupIndexIsComplete
	(const dng_big_table_group_index &index) const
	{

	if (!HasTag (tcBigTableGroupIndex))
		return index.IsEmpty ();

	const dng_tag_updater &tag = ExistingTag (tcBigTableGroupIndex);

	if (tag.fTagCount % 32 != 0)
		return false;

	return index.Map ().size () == tag.fTagCount / 32;

	}

/*****************************************************************************/

bool dng_ifd_updater::MoveTagToIFD (dng_ifd_updater &dstIFD,
									uint32 tagCode)
	{
	
	for (size_t j = 0; j < fTag.size (); j++)
		{
		
		if (fTag [j] . fTagCode == tagCode)
			{
			
			if (!dstIFD.HasTag (tagCode))
				{
	
				dng_tag_updater tag = fTag [j];
				
				dstIFD.fTag.push_back (tag);
				
				}
			
			fTag.erase (fTag.begin () + j);
			
			return true;
			
			}
			
		}
		
	return false;
			
	}

/*****************************************************************************/

void dng_ifd_updater::UpdateAdobeData (dng_file_updater &updater,
									   const dng_fingerprint &iptcDigest)
	{

	// CR-4208475 U-C3: A copy of a shared AdobeData value, with the new
	// digest, to replace the value with once the resources are parsed.

	AutoPtr<dng_memory_block> sharedCopy;

	uint32 sharedType = 0;
	uint64 sharedCount = 0;
	
	if (HasTag (tcAdobeData))
		{
		
		const dng_tag_updater &adobeData (ExistingTag (tcAdobeData));
		
		dng_stream &stream (updater.Stream ());
			
		TempBigEndian tempBigEndian (stream);
			
		stream.SetReadPosition (adobeData.fTagOffset);
			
		uint64 nextOffset = stream.Position ();
		uint64 lastOffset = SafeUint64Add (nextOffset,
										   adobeData.TagSize ());
	
		while (nextOffset <= lastOffset &&
			   12 <= lastOffset - nextOffset)
			{
			
			stream.SetReadPosition (nextOffset);
			
			// Tag signature (4-character code):
			
			uint32 tagSignature = stream.Get_uint32 ();
			
			// Tag ID (16-bit integer):
			
			uint32 tagID = stream.Get_uint16 ();
			
			// Tag name (pascal string):
			
			char tagName [256];
			
				{
			
				uint32 tagNameCount = stream.Get_uint8 ();

				const uint32 tagNamePad = (tagNameCount & 1) == 0 ? 1 : 0;

				if (lastOffset - stream.Position () <
					(uint64) tagNameCount + tagNamePad + 4)
					{
					return;
					}
			
				stream.Get (tagName, tagNameCount);
			
				tagName [tagNameCount] = 0;
			
				if ((tagNameCount & 1) == 0)
					{
					(void) stream.Get_uint8 ();
					}
					
				}
				
			// Tag data size:
				
			uint32 tagSize = stream.Get_uint32 ();
			
			// Check validity of size.
			
			if ((uint64) tagSize > lastOffset - stream.Position ())
				{
				return;
				}
			
			// Find next offset.

			if (tagSize == 0xFFFFFFFFu)
				{
				return;
				}

			const uint32 paddedTagSize = RoundUp2 (tagSize);

			uint64 newOffset = SafeUint64Add (stream.Position (),
											  paddedTagSize);

			if (newOffset <= nextOffset ||
				newOffset > lastOffset)
				{
				return;
				}

			nextOffset = newOffset;
			
			if (tagSignature == DNG_CHAR4 ('8', 'B', 'I', 'M') &&
				tagID == 1061 &&
				tagSize == 16)
				{
				
				dng_fingerprint oldDigest;
				
				stream.Get (oldDigest);
				
				if (iptcDigest != oldDigest)
					{

					// CR-4208475 U-C3: Patching storage that another directory
					// or value shares would change that one too. Then write a
					// copy of the whole value instead, which UpdateTag appends
					// since the storage is shared. Only byte types can be
					// copied as is; otherwise the old digest stays.

					const uint64 valueBytes = adobeData.TagSize ();

					if (updater.SharesOriginalStorage (adobeData.fTagOffset,
													   valueBytes))
						{

						if ((adobeData.fTagType == ttByte ||
							 adobeData.fTagType == ttUndefined) &&
							valueBytes <= 0xFFFFFFFF)
							{

							const uint64 digestOffset = stream.Position () - 16;

							sharedCopy.Reset (updater.Host ().Allocate
											  ((uint32) valueBytes));

							stream.SetReadPosition (adobeData.fTagOffset);

							stream.Get (sharedCopy->Buffer (),
										(uint32) valueBytes);

							memcpy (sharedCopy->Buffer_uint8 () +
										(digestOffset - adobeData.fTagOffset),
									iptcDigest.Data (),
									16);

							sharedType	= adobeData.fTagType;
							sharedCount = adobeData.fTagCount;

							}

						break;

						}
					
					stream.SetWritePosition (stream.Position () - 16);
					
					#if qLogDNGUpdateMetadata
					
					LogPrint ("DNGUpdateMetadata: Updating Adobe IPTC Digest, offset = %llu\n",
							  (unsigned long long) stream.Position ());
						
					#endif
 
					stream.Put (iptcDigest);
					
					}
				
				return;
				
				}
		
			}
		
		}

	// Outside the big-endian parse, write the copy in the file's order.

	if (sharedCopy.Get ())
		{

		UpdateTag (updater,
				   tcAdobeData,
				   sharedType,
				   sharedCount,
				   sharedCopy->Buffer ());

		}
	 
	}

/*****************************************************************************/

dng_file_updater::dng_file_updater (dng_host &host,
									dng_stream &stream)
		
	:	fHost	(host)
	,	fStream (stream)
	
	,	fTruncateOnFailure (true)
	,	fTruncateToLength  (fStream.Length ())
	
	{
	
	}

/*****************************************************************************/

dng_file_updater::~dng_file_updater ()
	{
	
	if (fTruncateOnFailure)
		{
		
		try
			{
			fStream.Flush ();
			}
		catch (...)
			{
			}
			
		try
			{
			fStream.SetLength (fTruncateToLength);
			}
		catch (...)
			{
			}
			
		}
	
	}
	
/*****************************************************************************/

void dng_file_updater::ParseHeader ()
	{
	
	Stream ().SetReadPosition (0);
	
	uint16 byteOrder = Stream ().Get_uint16 ();
	
	if (byteOrder == byteOrderII)
		{
		Stream ().SetLittleEndian ();
		}
		
	else if (byteOrder == byteOrderMM)
		{
		Stream ().SetBigEndian ();
		}
		
	else
		{
		ThrowBadFormat ();
		}
		
	uint16 magic = Stream ().Get_uint16 ();
	
	if (magic != magicTIFF &&
		magic != magicBigTIFF)
		{
		ThrowBadFormat ();
		}
		
	fBigTIFF = (magic == magicBigTIFF);
	
	if (fBigTIFF)
		{
		
		uint16 byteSize = Stream ().Get_uint16 ();
		uint16 zeroPad	= Stream ().Get_uint16 ();
		
		if (byteSize != 8 || zeroPad != 0)
			{
			ThrowBadFormat ();
			}
		
		}
		
	// Parse IFD 0.
	
	uint64 ifd0_offset = fBigTIFF ? Stream ().Get_uint64 ()
								  : Stream ().Get_uint32 ();
	
	Stream ().SetReadPosition (ifd0_offset);
	
	IFD0 ().Parse (*this);
	
	fIFD0_old = IFD0 ();
	
	// See if this is a DNG format file (vs a normal TIFF file).
	
	fIsDNG = false;
	
	if (IFD0 ().HasTag (tcDNGVersion))
		{
		
		const dng_tag_updater &dngVersionTag (IFD0 ().ExistingTag (tcDNGVersion));
		
		uint32 dngVersion = (((uint32) dngVersionTag.fTagValue8 [0]) << 24) |
							(((uint32) dngVersionTag.fTagValue8 [1]) << 16) |
							(((uint32) dngVersionTag.fTagValue8 [2]) <<	 8) |
							(((uint32) dngVersionTag.fTagValue8 [3])	  );
							
		fIsDNG = (dngVersion != 0);
		
		}
		
	// Parse EXIF IFD, if any.
	
	if (IFD0 ().HasTag (tcExifIFD))
		{
		
		const dng_tag_updater &exifTag (IFD0 ().ExistingTag (tcExifIFD));
		
		uint64 exif_offset = exifTag.Get_uint64 (*this);
		
		if (exif_offset)
			{
		
			Stream ().SetReadPosition (exif_offset);
			
			EXIF ().Parse (*this);
			
			fEXIF_old = EXIF ();
			
			}
			
		}
		
	// Parse GPS IFD, if any.
	
	if (IFD0 ().HasTag (tcGPSInfo))
		{
		
		const dng_tag_updater &gpsTag (IFD0 ().ExistingTag (tcGPSInfo));
		
		uint64 gps_offset = gpsTag.Get_uint64 (*this);
		
		if (gps_offset)
			{
		
			Stream ().SetReadPosition (gps_offset);
			
			GPS ().Parse (*this);
			
			fGPS_old = GPS ();
			
			}
			
		}

	// CR-4208475 U-C3: Index the storage the three IFDs use now. All of it
	// lies within the file: the directories were just read from it, and
	// only values with valid extents are counted.

	fOriginalStarts.clear ();
	fOriginalEnds.clear ();

	for (const dng_ifd_updater *ifd : { &fIFD0_old, &fEXIF_old, &fGPS_old })
		{

		const uint64 ifdBytes = ifd->DiskByteCount (*this);

		if (ifdBytes)
			{
			fOriginalStarts.push_back (ifd->Offset ());
			fOriginalEnds  .push_back (SafeUint64Add (ifd->Offset (), ifdBytes));
			}

		for (const dng_tag_updater &tag : ifd->Tags ())
			{

			if (tag.fExtentValid &&
				tag.TagSize () > InlineLimit ())
				{
				fOriginalStarts.push_back (tag.fTagOffset);
				fOriginalEnds  .push_back (tag.fTagOffset + tag.TagSize ());
				}

			}

		}

	std::sort (fOriginalStarts.begin (), fOriginalStarts.end ());
	std::sort (fOriginalEnds  .begin (), fOriginalEnds  .end ());

	// A directory that shares storage with another directory or value must
	// not be rewritten in place: rewriting it would change the other, and
	// zeroing a moved directory's old block could erase the other. So
	// append every changed directory; the zeroing is filtered at the end
	// of the update (see DNGUpdateMetadata).

	AppendDirectoriesIfShared ();
		
	}

/*****************************************************************************/

void dng_file_updater::AppendDirectoriesIfShared ()
	{

	for (const dng_ifd_updater *ifd : { &fIFD0_old, &fEXIF_old, &fGPS_old })
		{

		if (SharesOriginalStorage (ifd->Offset (), ifd->DiskByteCount (*this)))
			{
			fAppendChangedIFDs = true;
			}

		}

	}

/*****************************************************************************/

void dng_file_updater::SetExternalRanges
	(const std::vector<std::pair<uint64, uint64> > &ranges)
	{

	fExternalRanges = &ranges;

	AppendDirectoriesIfShared ();

	}

/*****************************************************************************/

bool dng_file_updater::SharesOriginalStorage (uint64 offset,
											  uint64 count) const
	{

	if (count == 0)
		{
		return false;
		}

	// Ranges that start before this one ends, less those that end at or
	// before it starts: every range that overlaps it, which includes its
	// own range once.

	const uint64 end = SafeUint64Add (offset, count);

	const size_t starts = std::lower_bound (fOriginalStarts.begin (),
											fOriginalStarts.end (),
											end) - fOriginalStarts.begin ();

	const size_t ends = std::upper_bound (fOriginalEnds.begin (),
										  fOriginalEnds.end (),
										  offset) - fOriginalEnds.begin ();

	if (starts - ends > 1)
		{
		return true;
		}

	if (!fExternalRanges)
		{
		return false;
		}

	// The external ranges are sorted and do not overlap, so the last one
	// that starts before end reaches furthest, and overlaps this range
	// unless it ends at or before offset.

	const auto next = std::lower_bound (fExternalRanges->begin (),
										fExternalRanges->end (),
										end,
										[] (const std::pair<uint64, uint64> &r,
											uint64 value)
										{
										return r.first < value;
										});

	if (next == fExternalRanges->begin ())
		{
		return false;
		}

	const auto &last = *(next - 1);

	return last.first + last.second > offset;

	}

/*****************************************************************************/

void dng_file_updater::PrepareToAppend (uint64 count)
	{

	// CR-4207190: Tail compaction writes into dead space below the end of
	// the file. The caller has already checked that the space fits.

	if (fAppendCursor)
		{

		Stream ().SetWritePosition (fAppendCursor);

		Stream ().PadAlign2 ();

		fAppendCursor = SafeUint64Add (Stream ().Position (), count);

		return;

		}
	
	uint64 length = Stream ().Length ();
	
	if (!BigTIFF ())
		{
	
		if (length + (length & 1) + count > 0x0FFFFFFFFL)
			{
			
			if (IsDNG ())
				{
				ThrowImageTooBigDNG ();
				}
			else
				{
				ThrowImageTooBigTIFF ();
				}
				
			}
			
		}
	
	Stream ().SetWritePosition (length);
	
	Stream ().PadAlign2 ();
	
	}
		
/*****************************************************************************/

void dng_file_updater::MoveIFD0toEXIF (uint32 tagCode)
	{
	
	#if qLogDNGUpdateMetadata
	bool moved =
	#endif
	
	IFD0 ().MoveTagToIFD (EXIF (), tagCode);
	
	#if qLogDNGUpdateMetadata
	if (moved)
		{
		LogPrint ("DNGUpdateMetadata: Moving tag %s from IFD0 to EXIF\n",
				  LookupTagCode (0, tagCode));
		}
	#endif
	
	}
		
/*****************************************************************************/

void dng_file_updater::MoveEXIFtoIFD0 (uint32 tagCode)
	{

	#if qLogDNGUpdateMetadata
	bool moved =
	#endif
	
	EXIF ().MoveTagToIFD (IFD0 (), tagCode);
	
	#if qLogDNGUpdateMetadata
	if (moved)
		{
		LogPrint ("DNGUpdateMetadata: Moving tag %s from EXIF to IFD0\n",
				  LookupTagCode (0, tagCode));
		}
	#endif
	
	}

/*****************************************************************************/

void dng_file_updater::UpdateEXIF (dng_exif &exif)
	{
	
	// DNG and TIFF-EP allow EXIF tags in IFD0 as an option.  Move to
	// preferred IFDs for update.
	
	// Updatable EXIF tags
	
	MoveIFD0toEXIF (tcExifVersion);
	MoveIFD0toEXIF (tcDateTimeOriginal);
	MoveIFD0toEXIF (tcDateTimeDigitized);
	MoveIFD0toEXIF (tcSubsecTime);
	MoveIFD0toEXIF (tcSubsecTimeOriginal);
	MoveIFD0toEXIF (tcSubsecTimeDigitized);
	MoveIFD0toEXIF (tcOffsetTime);
	MoveIFD0toEXIF (tcOffsetTimeOriginal);
	MoveIFD0toEXIF (tcOffsetTimeDigitized);
	MoveIFD0toEXIF (tcUserComment);
	MoveIFD0toEXIF (tcCameraOwnerNameExif);
	MoveIFD0toEXIF (tcLensModelExif);
	
	// Read only EXIF tags
	
	MoveIFD0toEXIF (tcExposureTime);
	MoveIFD0toEXIF (tcShutterSpeedValue);
	MoveIFD0toEXIF (tcFNumber);
	MoveIFD0toEXIF (tcApertureValue);
	MoveIFD0toEXIF (tcBrightnessValue);
	MoveIFD0toEXIF (tcExposureBiasValue);
	MoveIFD0toEXIF (tcMaxApertureValue);
	MoveIFD0toEXIF (tcSubjectDistance);
	MoveIFD0toEXIF (tcFocalLength);
	MoveIFD0toEXIF (tcISOSpeedRatings);
	MoveIFD0toEXIF (tcSensitivityType);
	MoveIFD0toEXIF (tcStandardOutputSensitivity);
	MoveIFD0toEXIF (tcRecommendedExposureIndex);
	MoveIFD0toEXIF (tcISOSpeed);
	MoveIFD0toEXIF (tcISOSpeedLatitudeyyy);
	MoveIFD0toEXIF (tcISOSpeedLatitudezzz);
	MoveIFD0toEXIF (tcFlash);
	MoveIFD0toEXIF (tcExposureProgram);
	MoveIFD0toEXIF (tcMeteringMode);
	MoveIFD0toEXIF (tcLightSource);
	MoveIFD0toEXIF (tcSensingMethodExif);
	MoveIFD0toEXIF (tcFocalLengthIn35mmFilm);
	MoveIFD0toEXIF (tcFileSource);
	MoveIFD0toEXIF (tcSceneType);
	MoveIFD0toEXIF (tcCFAPatternExif);
	MoveIFD0toEXIF (tcCustomRendered);
	MoveIFD0toEXIF (tcExposureMode);
	MoveIFD0toEXIF (tcWhiteBalance);
	MoveIFD0toEXIF (tcGainControl);
	MoveIFD0toEXIF (tcContrast);
	MoveIFD0toEXIF (tcSaturation);
	MoveIFD0toEXIF (tcSharpness);
	MoveIFD0toEXIF (tcSubjectDistanceRange);
	MoveIFD0toEXIF (tcDigitalZoomRatio);
	MoveIFD0toEXIF (tcExposureIndexExif);
	MoveIFD0toEXIF (tcColorSpace);
	MoveIFD0toEXIF (tcFocalPlaneXResolutionExif);
	MoveIFD0toEXIF (tcFocalPlaneYResolutionExif);
	MoveIFD0toEXIF (tcFocalPlaneResolutionUnitExif);
	MoveIFD0toEXIF (tcSubjectArea);
	MoveIFD0toEXIF (tcMakerNote);
	MoveIFD0toEXIF (tcImageUniqueID);
	MoveIFD0toEXIF (tcCameraSerialNumberExif);
	MoveIFD0toEXIF (tcLensSpecificationExif);
	MoveIFD0toEXIF (tcLensMakeExif);
	MoveIFD0toEXIF (tcLensSerialNumberExif);
	MoveIFD0toEXIF (tcTemperature);
	MoveIFD0toEXIF (tcHumidity);
	MoveIFD0toEXIF (tcPressure);
	MoveIFD0toEXIF (tcWaterDepth);
	MoveIFD0toEXIF (tcAcceleration);
	MoveIFD0toEXIF (tcCameraElevationAngle);
	
	// Updatable IFD0 tags
	
	MoveEXIFtoIFD0 (tcDateTime);
	MoveEXIFtoIFD0 (tcArtist);
	MoveEXIFtoIFD0 (tcSoftware);
	MoveEXIFtoIFD0 (tcCopyright);
	MoveEXIFtoIFD0 (tcImageDescription);
	MoveEXIFtoIFD0 (tcImageNumber);
	
	// Read only IFD0 tags
	
	MoveEXIFtoIFD0 (tcMake);
	MoveEXIFtoIFD0 (tcModel);
	MoveEXIFtoIFD0 (tcCameraSerialNumber);
	MoveEXIFtoIFD0 (tcMakerNoteSafety);
	MoveEXIFtoIFD0 (tcLensInfo);
	MoveEXIFtoIFD0 (tcSelfTimerMode);
	MoveEXIFtoIFD0 (tcBatteryLevel);
	
	// Update EXIF version tag
	
	EXIF ().UpdateVersionTag (*this,
							  tcExifVersion,
							  ttUndefined,
							  exif.fExifVersion);
							  
	// Update DateTime tags.
	
	IFD0 ().UpdateDateTimeTag (*this,
							   tcDateTime,
							   exif.fDateTime);
							   
	EXIF ().UpdateStringTag (*this,
							 tcSubsecTime,
							 exif.fDateTime.Subseconds ());
							 
	if (exif.AtLeastVersion0231 () || EXIF ().HasTag (tcOffsetTime))
		{
		
		EXIF ().UpdateOffsetTimeTag (*this,
									 tcOffsetTime,
									 exif.fDateTime);

		}
		
	// Update DateTimeOriginal tags.
	
	EXIF ().UpdateDateTimeTag (*this,
							   tcDateTimeOriginal,
							   exif.fDateTimeOriginal);
							   
	EXIF ().UpdateStringTag (*this,
							 tcSubsecTimeOriginal,
							 exif.fDateTimeOriginal.Subseconds ());
							 
	if (exif.AtLeastVersion0231 () || EXIF ().HasTag (tcOffsetTimeOriginal))
		{
		
		EXIF ().UpdateOffsetTimeTag (*this,
									 tcOffsetTimeOriginal,
									 exif.fDateTimeOriginal);

		}
				
	// Update DateTimeDigitized tags.
	
	EXIF ().UpdateDateTimeTag (*this,
							   tcDateTimeDigitized,
							   exif.fDateTimeDigitized);
							   
	EXIF ().UpdateStringTag (*this,
							 tcSubsecTimeDigitized,
							 exif.fDateTimeDigitized.Subseconds ());
							 
	if (exif.AtLeastVersion0231 () || EXIF ().HasTag (tcOffsetTimeDigitized))
		{
		
		EXIF ().UpdateOffsetTimeTag (*this,
									 tcOffsetTimeDigitized,
									 exif.fDateTimeDigitized);

		}
				
	// Updatable string tags.
	
	IFD0 ().UpdateStringTag (*this,
							 tcImageDescription,
							 exif.fImageDescription);
		
	IFD0 ().UpdateStringTag (*this,
							 tcArtist,
							 exif.fArtist);
		
	IFD0 ().UpdateStringTag (*this,
							 tcSoftware,
							 exif.fSoftware);
							 
	IFD0 ().UpdateDualStringTag (*this,
								 tcCopyright,
								 exif.fCopyright,
								 exif.fCopyright2);
		
	EXIF ().UpdateEncodedTextTag (*this,
								  tcUserComment,
								  exif.fUserComment);
								  
	// OwnerName can be updated.
	
	if (exif.AtLeastVersion0230 () || EXIF ().HasTag (tcCameraOwnerNameExif))
		{
		
		EXIF ().UpdateStringTag (*this,
								 tcCameraOwnerNameExif,
								 exif.fOwnerName);
		
		}

	// LensModel can be updated.
	
	if (exif.AtLeastVersion0230 () || EXIF ().HasTag (tcLensModelExif))
		{
		
		EXIF ().UpdateStringTag (*this,
								 tcLensModelExif,
								 exif.fLensName);
		
		}
	
	// ImageNumber can be updated.
	
	if (IsDNG () || IFD0 ().HasTag (tcImageNumber))
		{
		
		IFD0 ().UpdateTag (*this,
						   tcImageNumber,
						   ttLong,
						   1,
						   &exif.fImageNumber,
						   exif.fImageNumber == 0xFFFFFFFF);
		
		}
		
	// All the GPS tags can be updated.

	GPS ().UpdateVersionTag (*this,
							 tcGPSVersionID,
							 ttByte,
							 exif.fGPSVersionID);
		
	GPS ().UpdateStringTag (*this,
							tcGPSLatitudeRef,
							exif.fGPSLatitudeRef);
	
	GPS ().UpdateTag (*this,
					  tcGPSLatitude,
					  ttRational,
					  3,
					  exif.fGPSLatitude,
					  !exif.fGPSLatitude [0].IsValid ());
	
	GPS ().UpdateStringTag (*this,
							tcGPSLongitudeRef,
							exif.fGPSLongitudeRef);
	
	GPS ().UpdateTag (*this,
					  tcGPSLongitude,
					  ttRational,
					  3,
					  exif.fGPSLongitude,
					  !exif.fGPSLongitude [0].IsValid ());
					  
	GPS ().UpdateByteTag (*this,
						  tcGPSAltitudeRef,
						  (uint8) exif.fGPSAltitudeRef,
						  exif.fGPSAltitudeRef == 0xFFFFFFFF);
		
	GPS ().UpdateRationalTag (*this,
							  tcGPSAltitude,
							  exif.fGPSAltitude);
	
	GPS ().UpdateTag (*this,
					  tcGPSTimeStamp,
					  ttRational,
					  3,
					  exif.fGPSTimeStamp,
					  !exif.fGPSTimeStamp [0].IsValid ());
					  
	GPS ().UpdateStringTag (*this,
							tcGPSSatellites,
							exif.fGPSSatellites);

	GPS ().UpdateStringTag (*this,
							tcGPSStatus,
							exif.fGPSStatus);

	GPS ().UpdateStringTag (*this,
							tcGPSMeasureMode,
							exif.fGPSMeasureMode);

	GPS ().UpdateRationalTag (*this,
							  tcGPSDOP,
							  exif.fGPSDOP);

	GPS ().UpdateStringTag (*this,
							tcGPSSpeedRef,
							exif.fGPSSpeedRef);

	GPS ().UpdateRationalTag (*this,
							  tcGPSSpeed,
							  exif.fGPSSpeed);

	GPS ().UpdateStringTag (*this,
							tcGPSTrackRef,
							exif.fGPSTrackRef);

	GPS ().UpdateRationalTag (*this,
							  tcGPSTrack,
							  exif.fGPSTrack);

	GPS ().UpdateStringTag (*this,
							tcGPSImgDirectionRef,
							exif.fGPSImgDirectionRef);

	GPS ().UpdateRationalTag (*this,
							  tcGPSImgDirection,
							  exif.fGPSImgDirection);

	GPS ().UpdateStringTag (*this,
							tcGPSMapDatum,
							exif.fGPSMapDatum);

	GPS ().UpdateStringTag (*this,
							tcGPSDestLatitudeRef,
							exif.fGPSDestLatitudeRef);

	GPS ().UpdateTag (*this,
					  tcGPSDestLatitude,
					  ttRational,
					  3,
					  exif.fGPSDestLatitude,
					  !exif.fGPSDestLatitude [0].IsValid ());

	GPS ().UpdateStringTag (*this,
							tcGPSDestLongitudeRef,
							exif.fGPSDestLongitudeRef);

	GPS ().UpdateTag (*this,
					  tcGPSDestLongitude,
					  ttRational,
					  3,
					  exif.fGPSDestLongitude,
					  !exif.fGPSDestLongitude [0].IsValid ());

	GPS ().UpdateStringTag (*this,
							tcGPSDestBearingRef,
							exif.fGPSDestBearingRef);

	GPS ().UpdateRationalTag (*this,
							  tcGPSDestBearing,
							  exif.fGPSDestBearing);

	GPS ().UpdateStringTag (*this,
							tcGPSDestDistanceRef,
							exif.fGPSDestDistanceRef);

	GPS ().UpdateRationalTag (*this,
							  tcGPSDestDistance,
							  exif.fGPSDestDistance);

	GPS ().UpdateEncodedTextTag (*this,
								 tcGPSProcessingMethod,
								 exif.fGPSProcessingMethod);

	GPS ().UpdateEncodedTextTag (*this,
								 tcGPSAreaInformation,
								 exif.fGPSAreaInformation);

	GPS ().UpdateStringTag (*this,
							tcGPSDateStamp,
							exif.fGPSDateStamp);

	GPS ().UpdateShortTag (*this,
						   tcGPSDifferential,
						   (uint16) exif.fGPSDifferential,
						   exif.fGPSDifferential == 0xFFFFFFFF);

	GPS ().UpdateRationalTag (*this,
							  tcGPSHPositioningError,
							  exif.fGPSHPositioningError);
	
	}
		
/*****************************************************************************/

bool dng_file_updater::UpdateIFD (dng_ifd_updater &ifd_new,
								  const dng_ifd_updater &ifd_old)
	{
	
	// We don't attempt to preserve sort order while editing, so just
	// sort them here.
	
	ifd_new.SortTags ();
	
	if (ifd_new != ifd_old)
		{
		
		uint32 newByteCount = ifd_new.ByteCount (*this);
		uint32 oldByteCount = ifd_old.ByteCount (*this);
		
		if (newByteCount > oldByteCount ||
			(fAppendChangedIFDs && newByteCount != 0))
			{
			
			PrepareToAppend (newByteCount);
											
			ifd_new.SetOffset (Stream ().Position ());
			
			ifd_new.Write (*this);
			
			AddZeroRange (ifd_old.Offset (),
						  oldByteCount);
			
			}
			
		else if (newByteCount == 0)
			{
			
			ifd_new.SetOffset (0);
			
			AddZeroRange (ifd_old.Offset (),
						  oldByteCount);
			
			}
			
		else
			{
			
			fTruncateOnFailure = false;
		
			ifd_new.Write (*this);
			
			AddZeroRange (ifd_new.Offset () + newByteCount,
						  oldByteCount - newByteCount);
			
			}
			
		return true;
		
		}
		
	return false;
	
	}

/*****************************************************************************/

void dng_file_updater::UpdateHeader ()
	{
	
	// Do we need to update EXIF IFD?
	
	if (UpdateIFD (EXIF (), fEXIF_old))
		{
		
		#if qLogDNGUpdateMetadata
		LogPrint ("DNGUpdateMetadata: Replaced EXIF IFD, old entries = %u, new entries = %u\n",
				  fEXIF_old.EntryCount (),
				  EXIF ().EntryCount ());
		#endif
				
		if (EXIF ().Offset () != fEXIF_old.Offset ())
			{
			
			if (BigTIFF ())
				{
				
				uint64 offset64 = EXIF ().Offset ();
				
				IFD0 ().UpdateTag (*this,
								   tcExifIFD,
								   ttLong8,
								   1,
								   &offset64,
								   EXIF ().EntryCount () == 0);
				
				}
				
			else
				{
				
				uint32 offset32 = (uint32) EXIF ().Offset ();
				
				IFD0 ().UpdateTag (*this,
								   tcExifIFD,
								   ttLong,
								   1,
								   &offset32,
								   EXIF ().EntryCount () == 0);
				
				}
			
			}
		
		}
	
	// Do we need to update GPS IFD?
	
	if (UpdateIFD (GPS (), fGPS_old))
		{
		
		#if qLogDNGUpdateMetadata
		LogPrint ("DNGUpdateMetadata: Replaced GPS IFD, old entries = %u, new entries = %u\n",
				  fGPS_old.EntryCount (),
				  GPS ().EntryCount ());
		#endif
				
		if (GPS ().Offset () != fGPS_old.Offset ())
			{
			
			if (BigTIFF ())
				{
				
				uint64 offset64 = GPS ().Offset ();
				
				IFD0 ().UpdateTag (*this,
								   tcGPSInfo,
								   ttLong8,
								   1,
								   &offset64,
								   GPS ().EntryCount () == 0);
				
				}
				
			else
				{
				
				uint32 offset32 = (uint32) GPS ().Offset ();
				
				IFD0 ().UpdateTag (*this,
								   tcGPSInfo,
								   ttLong,
								   1,
								   &offset32,
								   GPS ().EntryCount () == 0);
				
				}
			
			}
		
		}
		
	// Do we need to update IFD 0?
	
	if (UpdateIFD (IFD0 (), fIFD0_old))
		{

		#if qLogDNGUpdateMetadata
		LogPrint ("DNGUpdateMetadata: Replaced IFD0, old entries = %u, new entries = %u\n",
				  fIFD0_old.EntryCount (),
				  IFD0 ().EntryCount ());
		#endif
				
		fTruncateOnFailure = false;
		
		if (IFD0 ().Offset () != fIFD0_old.Offset ())
			{
		
			#if qLogDNGUpdateMetadata
			LogPrint ("DNGUpdateMetadata: Patching IFD0 offset\n");
			#endif
				
			WriteIFD0OffsetToHeader ();
			
			}
			
		}
	
	Stream ().Flush ();
	
	fTruncateOnFailure = false;
			
	}

/*****************************************************************************/

void dng_file_updater::WriteIFD0OffsetToHeader ()
	{

	if (BigTIFF ())
		{

		Stream ().SetWritePosition (8);

		Stream ().Put_uint64 (IFD0 ().Offset ());

		}

	else
		{

		Stream ().SetWritePosition (4);

		Stream ().Put_uint32 ((uint32) IFD0 ().Offset ());

		}

	}

/*****************************************************************************/

void dng_file_updater::WriteIFDAtAppendPosition (dng_ifd_updater &ifd)
	{

	PrepareToAppend (ifd.ByteCount (*this));

	ifd.SetOffset (Stream ().Position ());

	ifd.Write (*this);

	}

/*****************************************************************************/

void dng_file_updater::CopyZeroRanges
	(std::vector<std::pair<uint64, uint64> > &ranges) const
	{

	for (const zero_range &range : fZeroRanges)
		ranges.push_back (std::make_pair (range.fOffset, range.fCount));

	}

/*****************************************************************************/

void dng_file_updater::DropZeroRangesOverlapping
	(const std::vector<std::pair<uint64, uint64> > &live)
	{

	std::vector<zero_range> kept;

	for (const zero_range &range : fZeroRanges)
		{

		// First live range starting after this range's start.

		auto next = std::upper_bound (live.begin (),
									  live.end (),
									  range.fOffset,
									  [] (uint64 offset,
										  const std::pair<uint64, uint64> &r)
										{
										return offset < r.first;
										});

		bool overlaps = (next != live.end () &&
						 next->first < range.fOffset + range.fCount);

		if (next != live.begin ())
			{

			const auto &prev = *(next - 1);

			overlaps = overlaps || prev.first + prev.second > range.fOffset;

			}

		if (!overlaps)
			kept.push_back (range);

		}

	fZeroRanges.swap (kept);

	}

/*****************************************************************************/

void dng_file_updater::AddZeroRange (uint64 offset,
									 uint64 count)
	{
	
	if (count)
		{
	
		zero_range range;
		
		range.fOffset = offset;
		range.fCount  = count;
		
		fZeroRanges.push_back (range);
		
		}
	
	}

/*****************************************************************************/

void dng_file_updater::ApplyZeroRanges ()
	{
	
	if (!fZeroRanges.empty ())
		{
		
		std::sort (fZeroRanges.begin (), fZeroRanges.end ());
		
		for (size_t j = 0; j < fZeroRanges.size (); j++)
			{
			
			#if qLogDNGUpdateMetadata
			
			LogPrint ("DNGUpdateMetadata: Zeroing byte range, offset = %llu, count = %llu\n",
					  (unsigned long long) fZeroRanges [j].fOffset,
					  (unsigned long long) fZeroRanges [j].fCount);
						 
			#endif
					
			Stream ().SetWritePosition (fZeroRanges [j].fOffset);
			
			Stream ().PutZeros (fZeroRanges [j].fCount);
			
			}
			
		Stream ().Flush ();
	
		}
	
	}
		
/*****************************************************************************/

void CleanUpMetadataForUpdate (dng_host &host,
							   dng_metadata &metadata,
							   bool wantsIPTC)
	{
	
	if (metadata.GetXMP () && metadata.GetExif ())
		{
		
		dng_xmp	 &newXMP  (*metadata.GetXMP	 ());
		dng_exif &newEXIF (*metadata.GetExif ());
		
		// Resync EXIF, remove EXIF tags from XMP.
	
		newXMP.SyncExif (newEXIF,
						 metadata.GetOriginalExif (),
						 false,
						 true);
						 
		if (!wantsIPTC)
			{
			
			metadata.ClearIPTC ();
			
			newXMP.ClearIPTCDigest ();
			
			}
			
		else
			{
			
			metadata.RebuildIPTC (host.Allocator (),
								  true);
								  
			if (metadata.IPTCLength ())
				{
				
				dng_fingerprint digest = metadata.IPTCDigest ();
				
				newXMP.SetIPTCDigest (digest);
				
				}
				
			else
				{
				
				newXMP.ClearIPTCDigest ();
			
				}
			
			}
						 
		}

	}

/*****************************************************************************/

// CR-4207190: Pruning unreferenced big tables and compacting the file tail.
//
// The in-place updater used to be append-only for big tables: resetting an
// AI edit stopped referencing its tables in the XMP, but their data and index
// entries stayed in the file forever. With pruning requested, a table is kept
// when the update references it (dictionary, group index, or its fingerprint
// anywhere in the XMP text being written); other index entries are dropped.
//
// Safety contract:
// - Pruning runs only when the existing index parses completely.
// - A dropped table's bytes are zeroed and reclaimed only when its range is
//   inside the file and overlaps no other index entry, no IFD or tag value the
//   updater knows about, and no image data (strips, tiles, JPEG thumbnail) of
//   any IFD. Otherwise only its index entry is removed.
// - Compaction runs after the normal update has committed. It moves only
//   position-independent IFD0 values (XMP, IPTC, big table index tags) and
//   IFD blocks, writes them into space that the committed file no longer
//   references, commits by repointing the header at the new IFD0, and only
//   then truncates. A failure before the commit leaves the committed file
//   untouched; a failure after it leaves a valid file with extra tail bytes.

struct dng_update_extent
	{

	uint64 fOffset = 0;
	uint64 fCount  = 0;

	uint64 End () const
		{
		return fOffset + fCount;
		}

	bool Overlaps (const dng_update_extent &other) const
		{
		return fCount && other.fCount &&
			   fOffset < other.End () &&
			   other.fOffset < End ();
		}

	};

/*****************************************************************************/

static void AddUpdateExtent (std::vector<dng_update_extent> &extents,
							 uint64 offset,
							 uint64 count)
	{

	if (count)
		{

		dng_update_extent extent;

		extent.fOffset = offset;
		extent.fCount  = count;

		extents.push_back (extent);

		}

	}

/*****************************************************************************/

// Merges overlapping and adjacent extents, and extents separated by at most
// slack bytes. Protected extents use a slack of one, so that tiles with pad
// bytes between them collapse to few extents (also protecting the pad bytes
// is conservative).

static void CoalesceUpdateExtents (std::vector<dng_update_extent> &extents,
								   uint64 slack)
	{

	std::sort (extents.begin (),
			   extents.end (),
			   [] (const dng_update_extent &a, const dng_update_extent &b)
				{
				return a.fOffset < b.fOffset;
				});

	std::vector<dng_update_extent> merged;

	for (const dng_update_extent &extent : extents)
		{

		if (!merged.empty () && extent.fOffset <= merged.back ().End () + slack)
			{

			dng_update_extent &last = merged.back ();

			last.fCount = Max_uint64 (last.End (), extent.End ()) - last.fOffset;

			}

		else
			merged.push_back (extent);

		}

	extents.swap (merged);

	}

/*****************************************************************************/

// Every byte a TIFF reader can reach through the file's tag structure: the
// header, and for every IFD reachable through NextIFD chains, SubIFDs, EXIF,
// GPS, Interoperability, Kodak private IFDs, ExtraCameraProfiles, and any
// IFD-typed tag, its IFD block, out-of-line tag values, and strip, tile, and
// JPEG thumbnail data. This is generic, so
// it also covers files rewritten by other tools, where stale big table
// offsets may point at live data. Bytes referenced only from inside opaque
// values (such as MakerNote internals) are not followed.
//
// externalRefs (optional): set true unless the file is known not to hold an
// opaque value that references bytes outside itself by absolute offset,
// which the walk cannot see. Only a DNG (IFD0 has DNGVersion) with no EXIF
// MakerNote, and no DNGPrivateData other than Adobe's self-contained format,
// qualifies. Other TIFF files may carry such values in private tags (for
// example MetaMorph's UIC1Tag).
//
// skipIFDs: IFDs whose block and values the caller tracks itself (compaction
// may move them). Their image data and child IFDs are still collected. Since
// moving one only updates its usual parent pointer (header to IFD0, IFD0 to
// EXIF or GPS), any other reference to a skipped IFD fails the walk.
//
// Returns false (and the caller must not reclaim or truncate anything) when
// the structure cannot be fully accounted for.

static bool CollectReaderExtents (dng_stream &stream,
								  const std::set<uint64> &skipIFDs,
								  std::vector<dng_update_extent> &extents,
								  bool *externalRefs = nullptr)
	{

	// Generous caps: real files have far fewer IFDs and tiles.

	const uint32 kMaxIFDs		 = 4096;
	const uint64 kMaxDataEntries = uint64 (1) << 24;

	// CR-4208475 U-M2: Pointer arrays can repeat one IFD or profile offset
	// many times, so also cap the pointer references examined and the total
	// extents collected. Exceeding any cap only disables the optional
	// pruning and compaction (the caller sees false).

	const uint64 kMaxPointerRefs = uint64 (1) << 20;
	const size_t kMaxExtents	 = (size_t (1) << 24) + (size_t (1) << 20);

	struct pending_ifd
		{
		uint64 fOffset;
		uint64 fBase;				// Value offsets are relative to this.
		bool fBigEndian;
		bool fFollowPointers;		// False inside extended camera profiles.
		};

	// Set when IFD0 has a DNGVersion tag.

	bool isDNG = false;

	try
		{

		const uint64 length = stream.Length ();

		if (length < 8)
			return false;

		stream.SetReadPosition (0);

		const uint16 order = stream.Get_uint16 ();

		if (order != byteOrderII && order != byteOrderMM)
			return false;

		const bool fileBigEndian = (order == byteOrderMM);

		TempBigEndian fileOrder (stream, fileBigEndian);

		const uint16 magic = stream.Get_uint16 ();

		const bool bigTIFF = (magic == magicBigTIFF);

		uint64 firstIFD = 0;

		if (bigTIFF)
			{

			if (length < 16 ||
				stream.Get_uint16 () != 8 ||
				stream.Get_uint16 () != 0)
				{
				return false;
				}

			firstIFD = stream.Get_uint64 ();

			AddUpdateExtent (extents, 0, 16);

			}

		else
			{

			firstIFD = stream.Get_uint32 ();

			AddUpdateExtent (extents, 0, 8);

			}

		std::vector<pending_ifd> work;

		// An IFD's values resolve against its base, so the same block under
		// another base is a different set of values.

		std::set<std::pair<uint64, uint64> > visited;

		std::set<uint64> skipReferenced;

		// Every IFD ever queued, keyed like visited, so repeated references
		// are dropped when they are pushed rather than after they pile up.

		std::set<std::pair<uint64, uint64> > queued;

		uint64 pointerRefs = 0;

		uint64 dataEntries = 0;

		// Charges a pointer array's elements against kMaxPointerRefs, without
		// wrapping (BigTIFF counts are 64-bit).

		auto chargeRefs = [&] (uint64 count) -> bool
			{

			if (count > kMaxPointerRefs - pointerRefs)
				return false;

			pointerRefs += count;

			return true;

			};

		// Adds an extent, failing once kMaxExtents is exceeded.

		auto addExtent = [&] (uint64 offset, uint64 count) -> bool
			{

			AddUpdateExtent (extents, offset, count);

			return extents.size () <= kMaxExtents;

			};

		// Queues a child IFD. Returns false for a reference to a skipped IFD
		// that moving it would not update, or once kMaxIFDs distinct IFDs
		// have been queued.

		auto pushChild = [&] (uint64 child,
							  bool fromHeader,
							  bool fromSkipped,
							  uint32 tagCode,
							  const pending_ifd &like) -> bool
			{

			if (skipIFDs.count (child))
				{

				const bool usual = fromHeader ||
								   (fromSkipped && (tagCode == tcExifIFD ||
													tagCode == tcGPSInfo));

				if (!usual || !skipReferenced.insert (child).second)
					return false;

				}

			// The skipped-IFD alias check above must run before this
			// deduplication, so a repeated reference cannot hide an alias.

			if (!queued.insert (std::make_pair (child, like.fBase)).second)
				return true;

			if (queued.size () > kMaxIFDs)
				return false;

			work.push_back ({ child, like.fBase, like.fBigEndian, true });

			return true;

			};

		const pending_ifd root = { firstIFD, 0, fileBigEndian, true };

		if (firstIFD && !pushChild (firstIFD, true, false, 0, root))
			return false;

		while (!work.empty ())
			{

			const pending_ifd ifd = work.back ();

			work.pop_back ();

			if (!visited.insert (std::make_pair (ifd.fOffset,
												 ifd.fBase)).second)
				{
				continue;
				}

			if (visited.size () > kMaxIFDs)
				return false;

			TempBigEndian ifdOrder (stream, ifd.fBigEndian);

			// Extended camera profiles always use classic TIFF layout.

			const bool big = bigTIFF && ifd.fFollowPointers;

			const uint64 countBytes	 = big ? 8 : 2;
			const uint64 entryBytes	 = big ? 20 : 12;
			const uint64 offsetBytes = big ? 8 : 4;

			if (ifd.fOffset > length - countBytes)
				return false;

			stream.SetReadPosition (ifd.fOffset);

			const uint64 entries = big ? stream.Get_uint64 ()
									   : stream.Get_uint16 ();

			if (entries > 0xFFFF)
				return false;

			const uint64 blockBytes = countBytes +
									  entries * entryBytes +
									  offsetBytes;

			if (blockBytes > length - ifd.fOffset)
				return false;

			const bool skip = skipIFDs.count (ifd.fOffset) != 0;

			if (!skip && !addExtent (ifd.fOffset, blockBytes))
				return false;

			// Image data arrays, paired after the entries are read.

			struct data_array
				{
				uint32 fType  = 0;
				uint64 fCount = 0;
				uint64 fPos	  = 0;
				bool fFound	  = false;
				};

			data_array stripOffsets;
			data_array stripCounts;
			data_array tileOffsets;
			data_array tileCounts;
			data_array jpegOffset;
			data_array jpegLength;

			for (uint64 j = 0; j < entries; j++)
				{

				const uint64 entry = ifd.fOffset + countBytes + j * entryBytes;

				stream.SetReadPosition (entry);

				const uint16 code = stream.Get_uint16 ();
				const uint16 type = stream.Get_uint16 ();

				const uint64 count = big ? stream.Get_uint64 ()
										 : stream.Get_uint32 ();

				const uint32 typeSize = TagTypeSize (type);

				// An unknown type has an unknown value size.

				if (typeSize == 0 || count > length)
					return false;

				const uint64 bytes = count * typeSize;

				uint64 valuePos = entry + 4 + (big ? 8 : 4);

				if (bytes > offsetBytes)
					{

					const uint64 offset = big ? stream.Get_uint64 ()
											  : stream.Get_uint32 ();

					valuePos = ifd.fBase + offset;

					// A zero offset overlaps the header, and the updater does
					// not track such a value, so it cannot be protected.

					if (offset == 0 ||
						valuePos > length ||
						bytes > length - valuePos)
						{
						return false;
						}

					if (!skip && !addExtent (valuePos, bytes))
						return false;

					}

				if (code == tcDNGVersion && ifd.fOffset == firstIFD)
					isDNG = true;

				if (externalRefs && code == tcMakerNote)
					*externalRefs = true;

				if (externalRefs && code == tcDNGPrivateData)
					{

					uint8 prefix [6] = { 0 };

					if (bytes >= sizeof (prefix))
						{

						stream.SetReadPosition (valuePos);

						stream.Get (prefix, sizeof (prefix));

						}

					if (memcmp (prefix, "Adobe", sizeof (prefix)) != 0)
						*externalRefs = true;

					}

				data_array array;

				array.fType	 = type;
				array.fCount = count;
				array.fPos	 = valuePos;
				array.fFound = true;

				switch (code)
					{

					case tcStripOffsets:		stripOffsets = array; break;
					case tcStripByteCounts:		stripCounts	 = array; break;
					case tcTileOffsets:			tileOffsets	 = array; break;
					case tcTileByteCounts:		tileCounts	 = array; break;
					case tcJPEGInterchangeFormat:		jpegOffset = array; break;
					case tcJPEGInterchangeFormatLength: jpegLength = array; break;

					case tcSubIFDs:
					case tcExifIFD:
					case tcGPSInfo:
					case tcInteroperabilityIFD:
					case tcKodakDCRPrivateIFD:
					case tcKodakKDCPrivateIFD:
						{

						if (!ifd.fFollowPointers)
							break;

						if (!chargeRefs (count))
							return false;

						for (uint64 k = 0; k < count; k++)
							{

							stream.SetReadPosition (valuePos + k * typeSize);

							const uint64 child = stream.TagValue_uint64 (type);

							if (child && !pushChild (child,
													 false,
													 skip,
													 code,
													 ifd))
								{
								return false;
								}

							}

						break;

						}

					case tcExtraCameraProfiles:
						{

						if (!ifd.fFollowPointers)
							break;

						if (!chargeRefs (count))
							return false;

						for (uint64 k = 0; k < count; k++)
							{

							stream.SetReadPosition (valuePos + k * typeSize);

							const uint64 profile = stream.TagValue_uint64 (type);

							if (profile > length - 8)
								return false;

							if (!addExtent (profile, 8))
								return false;

							stream.SetReadPosition (profile);

							const uint16 profileOrder = stream.Get_uint16 ();

							if (profileOrder != byteOrderII &&
								profileOrder != byteOrderMM)
								{
								return false;
								}

							const bool profileBigEndian =
								(profileOrder == byteOrderMM);

							TempBigEndian temp (stream, profileBigEndian);

							if (stream.Get_uint16 () != magicExtendedProfile)
								return false;

							const uint64 relative = stream.Get_uint32 ();

							if (relative < 8)
								return false;

							// Moving an updater-owned IFD would not update
							// a profile's reference to it.

							if (skipIFDs.count (profile + relative))
								return false;

							// CR-4208475 U-M2: Profiles share the push-time
							// deduplication and IFD cap.

							if (!queued.insert (std::make_pair (profile + relative,
																profile)).second)
								{
								continue;
								}

							if (queued.size () > kMaxIFDs)
								return false;

							work.push_back ({ profile + relative,
											  profile,
											  profileBigEndian,
											  false });

							}

						break;

						}

					default:
						{

						// Any other IFD-typed tag points at an IFD too.

						if (!ifd.fFollowPointers ||
							(type != ttIFD && type != ttIFD8))
							{
							break;
							}

						if (!chargeRefs (count))
							return false;

						for (uint64 k = 0; k < count; k++)
							{

							stream.SetReadPosition (valuePos + k * typeSize);

							const uint64 child = stream.TagValue_uint64 (type);

							if (child && !pushChild (child,
													 false,
													 skip,
													 code,
													 ifd))
								{
								return false;
								}

							}

						break;

						}

					}

				}

			// Image data: offset and byte count arrays must pair up.

			auto addData = [&] (const data_array &offsets,
								const data_array &counts) -> bool
				{

				if (!offsets.fFound && !counts.fFound)
					return true;

				if (!offsets.fFound || !counts.fFound ||
					offsets.fCount != counts.fCount)
					{
					return false;
					}

				dataEntries += offsets.fCount;

				if (dataEntries > kMaxDataEntries)
					return false;

				const uint32 offsetSize = TagTypeSize (offsets.fType);
				const uint32 countSize	= TagTypeSize (counts .fType);

				for (uint64 k = 0; k < offsets.fCount; k++)
					{

					stream.SetReadPosition (offsets.fPos + k * offsetSize);

					const uint64 offset = stream.TagValue_uint64 (offsets.fType);

					stream.SetReadPosition (counts.fPos + k * countSize);

					const uint64 bytes = stream.TagValue_uint64 (counts.fType);

					if (bytes == 0)
						continue;

					if (offset > length || bytes > length - offset)
						return false;

					if (!addExtent (offset, bytes))
						return false;

					}

				return true;

				};

			if (!addData (stripOffsets, stripCounts) ||
				!addData (tileOffsets,	tileCounts ) ||
				!addData (jpegOffset,	jpegLength ))
				{
				return false;
				}

			if (ifd.fFollowPointers)
				{

				stream.SetReadPosition (ifd.fOffset +
										countBytes +
										entries * entryBytes);

				const uint64 next = big ? stream.Get_uint64 ()
										: stream.Get_uint32 ();

				if (next && !pushChild (next, false, false, 0, ifd))
					return false;

				}

			}

		// CR-4208475 U-M2: Coalesce inside the try, so that an allocation
		// failure here also just disables the optional pruning.

		CoalesceUpdateExtents (extents, 1);

		}

	catch (const dng_exception &)
		{
		return false;
		}

	catch (const std::bad_alloc &)
		{
		return false;
		}

	if (externalRefs && !isDNG)
		*externalRefs = true;

	return true;

	}

/*****************************************************************************/

// IFD blocks and valid out-of-line tag values of IFD0, EXIF, and GPS.

static void CollectUpdaterExtents (dng_file_updater &updater,
								   std::vector<dng_update_extent> &extents)
	{

	dng_ifd_updater *ifds [3] =
		{
		&updater.IFD0 (),
		&updater.EXIF (),
		&updater.GPS ()
		};

	for (dng_ifd_updater *ifd : ifds)
		{

		// CR-4208475 U-C3: An empty directory still in the file occupies its
		// count and next-IFD fields (DiskByteCount is zero otherwise).

		AddUpdateExtent (extents, ifd->Offset (), ifd->DiskByteCount (updater));

		for (const dng_tag_updater &tag : ifd->Tags ())
			{

			if (tag.fExtentValid &&
				tag.TagSize () > updater.InlineLimit ())
				{
				AddUpdateExtent (extents, tag.fTagOffset, tag.TagSize ());
				}

			}

		}

	}

/*****************************************************************************/

static int32 HexDigitValue (char c)
	{

	if (c >= '0' && c <= '9')
		return c - '0';

	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;

	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;

	return -1;

	}

/*****************************************************************************/

// Finds the candidate fingerprints whose 32-digit hex form (either case)
// appears anywhere in the XMP text. Every 32-digit window of every hex run
// is checked, so a fingerprint embedded in a longer hex string still counts
// as a reference. Cost is linear in the XMP size (times 32).

static void FindFingerprintsInText (const dng_memory_block &block,
									const std::set<dng_fingerprint> &candidates,
									std::set<dng_fingerprint> &found)
	{

	if (candidates.empty ())
		return;

	const char *text = block.Buffer_char ();

	const uint32 size = block.LogicalSize ();

	const uint32 kHexDigits = 2 * (uint32) dng_fingerprint::kDNGFingerprintSize;

	uint32 runLength = 0;

	for (uint32 index = 0; index < size; index++)
		{

		if (HexDigitValue (text [index]) < 0)
			{
			runLength = 0;
			continue;
			}

		runLength++;

		if (runLength < kHexDigits)
			continue;

		const char *window = text + index + 1 - kHexDigits;

		char hex [2 * dng_fingerprint::kDNGFingerprintSize + 1];

		for (uint32 digit = 0; digit < kHexDigits; digit++)
			{

			const char c = window [digit];

			hex [digit] = (c >= 'a' && c <= 'f') ? (char) (c - 'a' + 'A') : c;

			}

		hex [kHexDigits] = 0;

		dng_fingerprint print;

		if (print.FromUtf8HexString (hex) &&
			candidates.find (print) != candidates.end ())
			{
			found.insert (print);
			}

		}

	}

/*****************************************************************************/

static void PruneUnreferencedBigTables
	(dng_file_updater &updater,
	 const dng_metadata &metadata,
	 const dng_memory_block &xmpBlock,
	 const std::vector<dng_update_extent> &protectedExtents,
	 bool canReclaim,
	 dng_big_table_index &index,
	 dng_big_table_group_index &groupIndex,
	 bool &indexDirty,
	 bool &groupIndexDirty)
	{

	// Collect the referenced set.

	std::set<dng_fingerprint> candidates;

	for (const auto &entry : index.Map ())
		candidates.insert (entry.first);

	for (const auto &group : groupIndex.Map ())
		{
		candidates.insert (group.first );
		candidates.insert (group.second);
		}

	std::set<dng_fingerprint> referenced;

	FindFingerprintsInText (xmpBlock, candidates, referenced);

	for (const auto &table : metadata.BigTableDictionary ().Map ())
		referenced.insert (table.first);

	// The metadata's group index is not a reference: after a read it holds
	// every group from the file, including groups the current settings no
	// longer use. Groups are kept only through the references above.

	// A group stays while its group digest or its instance is referenced, and
	// a kept group keeps its instance table.

	dng_big_table_group_index keptGroups;

	for (const auto &group : groupIndex.Map ())
		{

		if (referenced.count (group.first ) ||
			referenced.count (group.second))
			{

			keptGroups.AddEntry (group.first, group.second);

			referenced.insert (group.second);

			}

		}

	if (keptGroups.Map ().size () != groupIndex.Map ().size ())
		{

		groupIndex = keptGroups;

		groupIndexDirty = true;

		}

	// Rebuild the table index from the referenced entries.

	std::vector<dng_update_extent> indexExtents;

	for (const auto &entry : index.Map ())
		{
		AddUpdateExtent (indexExtents,
						 entry.second.fTableOffset,
						 entry.second.fTableSize);
		}

	// CR-4208475 U-L12: The reclaim checks below scanned every index extent
	// and every protected extent for each dropped table. Answer them by
	// binary search instead, with the same results. A reclaimable extent
	// lies in the file, and an extent whose end wraps can never overlap
	// one, so leave those out.

	std::vector<uint64> indexStarts;
	std::vector<uint64> indexEnds;

	for (const dng_update_extent &e : indexExtents)
		{

		if (e.End () >= e.fOffset)
			{
			indexStarts.push_back (e.fOffset);
			indexEnds  .push_back (e.End ());
			}

		}

	std::sort (indexStarts.begin (), indexStarts.end ());
	std::sort (indexEnds  .begin (), indexEnds  .end ());

	// The index extents (all nonempty) that overlap a nonempty extent are
	// those starting before its end, less those ending at or before its
	// start; every one of the latter is also one of the former.

	auto indexOverlapCount = [&indexStarts, &indexEnds]
							 (const dng_update_extent &e) -> size_t
		{

		const size_t startsBefore =
			std::lower_bound (indexStarts.begin (),
							  indexStarts.end (),
							  e.End ()) - indexStarts.begin ();

		const size_t endsBefore =
			std::upper_bound (indexEnds.begin (),
							  indexEnds.end (),
							  e.fOffset) - indexEnds.begin ();

		return startsBefore - endsBefore;

		};

	std::vector<dng_update_extent> protectedUnion;

	for (const dng_update_extent &e : protectedExtents)
		{

		if (e.End () >= e.fOffset)
			{
			protectedUnion.push_back (e);
			}

		}

	CoalesceUpdateExtents (protectedUnion, 0);

	auto overlapsProtected = [&protectedUnion] (const dng_update_extent &e)
		{

		auto next = std::upper_bound (protectedUnion.begin (),
									  protectedUnion.end (),
									  e,
									  [] (const dng_update_extent &a,
										  const dng_update_extent &b)
										{
										return a.fOffset < b.fOffset;
										});

		if (next != protectedUnion.end () && next->fOffset < e.End ())
			return true;

		return next != protectedUnion.begin () &&
			   (next - 1)->End () > e.fOffset;

		};

	dng_big_table_index keptIndex;

	const uint64 length = updater.Stream ().Length ();

	for (const auto &entry : index.Map ())
		{

		if (referenced.count (entry.first))
			{

			keptIndex.AddEntry (entry.first,
								entry.second.fTableSize,
								entry.second.fTableOffset);

			continue;

			}

		indexDirty = true;

		dng_update_extent extent;

		extent.fOffset = entry.second.fTableOffset;
		extent.fCount  = entry.second.fTableSize;

		// Every index entry overlaps itself, so require exactly one overlap
		// among the index entries. Empty extents overlap nothing.

		const bool reclaim = canReclaim &&
							 extent.fOffset <= length &&
							 extent.fCount <= length - extent.fOffset &&
							 extent.fCount != 0 &&
							 indexOverlapCount (extent) == 1 &&
							 !overlapsProtected (extent);

		#if qLogDNGUpdateMetadata

		LogPrint ("DNGUpdateMetadata: Pruning big table <%s>, size = %u, "
				  "offset = %llu, reclaim = %d\n",
				  dng_xmp::EncodeFingerprint (entry.first).Get (),
				  (unsigned) entry.second.fTableSize,
				  (unsigned long long) entry.second.fTableOffset,
				  (int) reclaim);

		#endif

		if (reclaim)
			updater.AddZeroRange (extent.fOffset, extent.fCount);

		}

	if (indexDirty)
		index = keptIndex;

	}

/*****************************************************************************/

static bool IsRelocatableTagValue (uint32 tagCode)
	{

	// Values without internal file offsets. Moving them only changes the
	// offset in their IFD0 entry. (Big table offsets point at table data;
	// when tables move, compaction rewrites the index instead of copying it.)

	switch (tagCode)
		{

		case tcXMP:
		case tcIPTC_NAA:
		case tcBigTableDigests:
		case tcBigTableOffsets:
		case tcBigTableByteCounts:
		case tcBigTableGroupIndex:
			return true;

		default:
			return false;

		}

	}

/*****************************************************************************/

static uint64 AlignUp2 (uint64 offset)
	{
	return offset + (offset & 1);
	}

/*****************************************************************************/

static void LogCompactionSkipped (const char *reason)
	{

	#if qLogDNGUpdateMetadata

	LogPrint ("DNGUpdateMetadata: Tail compaction skipped: %s\n", reason);

	#else

	(void) reason;

	#endif

	}

/*****************************************************************************/

// Offsets of the IFD0, EXIF, and GPS directories, which dng_file_updater
// tracks (and may relocate) itself.

static std::set<uint64> CollectUpdaterIFDOffsets (dng_host &host,
												  dng_stream &stream)
	{

	std::set<uint64> offsets;

	dng_file_updater probe (host, stream);

	probe.ParseHeader ();

	for (dng_ifd_updater *ifd : { &probe.IFD0 (),
								  &probe.EXIF (),
								  &probe.GPS () })
		{

		if (ifd->EntryCount () != 0)
			offsets.insert (ifd->Offset ());

		}

	return offsets;

	}

/*****************************************************************************/

// True when every byte of [offset, offset + count) is zero.

static bool RangeIsAllZero (dng_host &host,
							dng_stream &stream,
							uint64 offset,
							uint64 count)
	{

	const uint32 kChunk = 1024 * 1024;

	AutoPtr<dng_memory_block> buffer
		(host.Allocate ((uint32) Min_uint64 (count, kChunk)));

	const uint8 *bytes = buffer->Buffer_uint8 ();

	stream.SetReadPosition (offset);

	while (count)
		{

		const uint32 chunk = (uint32) Min_uint64 (count, kChunk);

		stream.Get (buffer->Buffer (), chunk);

		for (uint32 j = 0; j < chunk; j++)
			{

			if (bytes [j])
				return false;

			}

		count -= chunk;

		}

	return true;

	}

/*****************************************************************************/

// Shrinks a file whose tail holds space that nothing references. deadRanges
// lists the space the just-committed update zeroed (offset, count). Space
// earlier saves zeroed is unknown to this one, so an untracked gap that lies
// beyond every pinned extent and is entirely zero bytes counts as dead too:
// the structure walk has accounted for everything a reader can reach, so
// nothing references it. That holds only when no opaque value (such as a
// MakerNote) can reference bytes by absolute offset; otherwise such gaps
// stay pinned. Any other byte of the file that is neither dead nor a known
// IFD, tag value, or big table counts as unknown and is never moved or
// truncated over.
//
// Items that can move into the dead space: the IFD0, EXIF, and GPS blocks,
// IFD0's XMP, IPTC, and big table index values, and live big tables (so a
// table kept after a dropped one does not stop the file shrinking). Moving a
// table rewrites the index with its new offset.

static void CompactUpdatedFileTail
	(dng_host &host,
	 dng_stream &stream,
	 const std::vector<std::pair<uint64, uint64> > &deadRanges)
	{

	enum ExtentKind
		{
		kExtentPinned,
		kExtentMovable,
		kExtentDead
		};

	struct TailExtent
		{
		dng_update_extent fExtent;
		ExtentKind fKind = kExtentPinned;
		uint32 fIFD = 0;			// 0 = IFD0, 1 = EXIF, 2 = GPS
		uint32 fTagCode = 0;		// 0 for an IFD block or a big table
		bool fIsTable = false;		// A live big table (index entries below)
		std::vector<dng_fingerprint> fTableDigests;
		};

	// Everything a reader can reach outside the updater's view (image data,
	// SubIFDs, previews, other IFD chains) never moves, so it pins the tail.
	// The updater tracks IFD0, EXIF, and GPS blocks and values itself.

	const std::set<uint64> updaterIFDs = CollectUpdaterIFDOffsets (host, stream);

	std::vector<dng_update_extent> readerExtents;

	bool externalRefs = false;

	if (!CollectReaderExtents (stream, updaterIFDs, readerExtents, &externalRefs))
		{
		LogCompactionSkipped ("file structure not fully accounted for");
		return;
		}

	dng_file_updater updater (host, stream);

	updater.ParseHeader ();

	// CR-4208475 U-C2: Compaction finds a moved value's IFD0 entry, and
	// regenerates the big table index, by tag code, through RequiredTag,
	// which returns the first entry with that code. With duplicate entries,
	// a moved value's new offset reached only the first, leaving another
	// entry pointing at space compaction reuses or truncates. Duplicates
	// are nonconforming, so keep such files as saved, without compacting.
	// Inline entries count too, since moving tables rewrites the index.

		{

		std::set<uint32> relocatableCodes;

		for (const dng_tag_updater &tag : updater.IFD0 ().Tags ())
			{

			if (IsRelocatableTagValue (tag.fTagCode) &&
				!relocatableCodes.insert (tag.fTagCode).second)
				{
				LogCompactionSkipped ("duplicate IFD0 tag");
				return;
				}

			}

		}

	const uint64 length = stream.Length ();

	dng_ifd_updater *ifds [3] =
		{
		&updater.IFD0 (),
		&updater.EXIF (),
		&updater.GPS ()
		};

	std::vector<TailExtent> extents;

	auto addExtent = [&extents] (uint64 offset,
								 uint64 count,
								 ExtentKind kind,
								 uint32 ifd,
								 uint32 tagCode)
		{

		if (count)
			{

			TailExtent extent;

			extent.fExtent.fOffset = offset;
			extent.fExtent.fCount  = count;
			extent.fKind		   = kind;
			extent.fIFD			   = ifd;
			extent.fTagCode		   = tagCode;

			extents.push_back (extent);

			}

		};

	for (uint32 i = 0; i < 3; i++)
		{

		const dng_ifd_updater &ifd = *ifds [i];

		if (ifd.EntryCount () == 0)
			continue;

		addExtent (ifd.Offset (),
				   ifd.ByteCount (updater),
				   kExtentMovable,
				   i,
				   0);

		for (const dng_tag_updater &tag : ifd.Tags ())
			{

			if (tag.TagSize () <= updater.InlineLimit ())
				continue;

			// A value outside the file cannot be accounted for.

			if (!tag.fExtentValid)
				{
				LogCompactionSkipped ("tag value outside the file");
				return;
				}

			const bool movable = (i == 0) &&
								 IsRelocatableTagValue (tag.fTagCode);

			addExtent (tag.fTagOffset,
					   tag.TagSize (),
					   movable ? kExtentMovable : kExtentPinned,
					   i,
					   tag.fTagCode);

			}

		}

	dng_big_table_index index;

	updater.IFD0 ().ParseBigTableIndex (updater, index);

	if (!updater.IFD0 ().BigTableIndexIsComplete (index))
		{
		LogCompactionSkipped ("incomplete big table index");
		return;
		}

	// Pinned extents may overlap each other (the reader and updater views
	// share some values) since none of them moves, so merge them. Dead ranges
	// are merged only where they touch, so no live byte becomes dead.

	std::vector<dng_update_extent> pinned (readerExtents);
	std::vector<dng_update_extent> dead;

	for (const TailExtent &extent : extents)
		{

		if (extent.fKind == kExtentPinned)
			pinned.push_back (extent.fExtent);

		}

	// Live big tables. Only the index refers to a table, by offset, so a
	// table can move when the index is rewritten with its new offset.
	// Identical index entries (same offset and size) move together. A table
	// that overlaps other structure stays in place, and if any tables
	// partially overlap each other, all tables stay in place.

	std::map<std::pair<uint64, uint64>, std::vector<dng_fingerprint> > tableRanges;

	for (const auto &entry : index.Map ())
		{

		if (entry.second.fTableSize)
			{

			tableRanges [std::make_pair (entry.second.fTableOffset,
										 (uint64) entry.second.fTableSize)]
				.push_back (entry.first);

			}

		}

	bool tablesOverlap = false;

		{

		uint64 tableEnd = 0;

		for (const auto &range : tableRanges)
			{

			if (range.first.first < tableEnd)
				tablesOverlap = true;

			tableEnd = Max_uint64 (tableEnd,
								   range.first.first + range.first.second);

			}

		}

	std::vector<dng_update_extent> otherPinned (pinned);

	CoalesceUpdateExtents (otherPinned, 0);

	auto overlapsOtherPinned = [&otherPinned] (const dng_update_extent &e)
		{

		auto next = std::upper_bound (otherPinned.begin (),
									  otherPinned.end (),
									  e.fOffset,
									  [] (uint64 offset,
										  const dng_update_extent &r)
										{
										return offset < r.fOffset;
										});

		if (next != otherPinned.end () && next->fOffset < e.End ())
			return true;

		return next != otherPinned.begin () &&
			   (next - 1)->End () > e.fOffset;

		};

	for (const auto &range : tableRanges)
		{

		dng_update_extent e;

		e.fOffset = range.first.first;
		e.fCount  = range.first.second;

		if (tablesOverlap || overlapsOtherPinned (e))
			{
			pinned.push_back (e);
			continue;
			}

		addExtent (e.fOffset, e.fCount, kExtentMovable, 0, 0);

		extents.back ().fIsTable	  = true;
		extents.back ().fTableDigests = range.second;

		}

	for (const auto &range : deadRanges)
		AddUpdateExtent (dead, range.first, range.second);

	CoalesceUpdateExtents (pinned, 0);
	CoalesceUpdateExtents (dead,   0);

	extents.erase (std::remove_if (extents.begin (),
								   extents.end (),
								   [] (const TailExtent &extent)
									{
									return extent.fKind == kExtentPinned;
									}),
				   extents.end ());

	for (const dng_update_extent &extent : pinned)
		addExtent (extent.fOffset, extent.fCount, kExtentPinned, 0, 0);

	for (const dng_update_extent &extent : dead)
		addExtent (extent.fOffset, extent.fCount, kExtentDead, 0, 0);

	// Every extent must lie inside the file, and after the merge above no two
	// extents may overlap: a movable extent overlapping anything, or dead
	// space overlapping live data, is unsafe. A sorted sweep finds any
	// overlap in O(n log n).

	std::sort (extents.begin (),
			   extents.end (),
			   [] (const TailExtent &a, const TailExtent &b)
				{
				return a.fExtent.fOffset < b.fExtent.fOffset;
				});

	uint64 sweepEnd = 0;

	for (const TailExtent &extent : extents)
		{

		const dng_update_extent &e = extent.fExtent;

		if (e.fOffset > length || e.fCount > length - e.fOffset)
			{
			LogCompactionSkipped ("extent outside the file");
			return;
			}

		if (e.fOffset < sweepEnd)
			{
			LogCompactionSkipped ("overlapping extents");
			return;
			}

		sweepEnd = Max_uint64 (sweepEnd, e.End ());

		}

	// Find the tail: the lowest offset such that every byte from it to the
	// end of the file is dead, movable, a word alignment pad byte (a single
	// byte at an odd offset), or an all-zero gap. Any other gap may be live
	// data we do not know about, so it pins the tail. The tail can never be
	// below a pinned extent, so only gaps beyond the last one are read.

	uint64 tail = 0;

	for (const TailExtent &extent : extents)
		{

		if (extent.fKind == kExtentPinned)
			tail = Max_uint64 (tail, extent.fExtent.End ());

		}

	const uint64 pinnedEnd = tail;

	std::vector<dng_update_extent> zeroGaps;

	auto classifyGap = [&] (uint64 start, uint64 end)
		{

		if (end <= start + ((start & 1) ? 1 : 0))
			return;

		if (end <= pinnedEnd)
			return;

		if (externalRefs)
			{
			tail = Max_uint64 (tail, end);
			return;
			}

		dng_update_extent gap;

		gap.fOffset = start;
		gap.fCount	= end - start;

		if (RangeIsAllZero (host, stream, start, end - start))
			zeroGaps.push_back (gap);

		else
			tail = Max_uint64 (tail, end);

		};

	// The sweep above sorted the extents and found no overlaps.

	uint64 covered = 0;

	for (const TailExtent &extent : extents)
		{

		classifyGap (covered, extent.fExtent.fOffset);

		covered = extent.fExtent.End ();

		}

	classifyGap (covered, length);

	for (const dng_update_extent &gap : zeroGaps)
		addExtent (gap.fOffset, gap.fCount, kExtentDead, 0, 0);

	// Partition and lay out the moved items from the tail. The destination
	// must lie entirely below every item being moved, so the committed
	// copies are never overwritten before the header switches to the new
	// ones. When the lowest item to move sits at the tail itself (it does
	// not need to move), leave it in place, raise the tail past it, and try
	// again; each pass raises the tail, so this terminates.

	bool rewriteIFD [3];

	std::vector<const TailExtent *> movedValues;

	std::vector<const TailExtent *> movedTables;

	const uint32 indexTags [3] = { tcBigTableDigests,
								   tcBigTableOffsets,
								   tcBigTableByteCounts };

	// List initialization rejects narrowing from a non-constant enum value.

	const uint32 indexOffsetType = updater.BigTIFF () ? ttLong8 : ttLong;

	const uint32 indexTypes [3] = { ttByte,
									indexOffsetType,
									ttLong };

	const uint64 indexCounts [3] = { 16 * (uint64) index.Map ().size (),
									 (uint64) index.Map ().size (),
									 (uint64) index.Map ().size () };

	uint64 newEnd = 0;

	// CR-4208475 U-L12: Each pass below scans every extent and can raise the
	// tail past just one item, so the search can take quadratic work. It
	// writes nothing, and compaction only saves space, so stop and skip
	// compaction beyond a work budget far above real files.

	const uint64 kMaxSearchWork = uint64 (1) << 26;

	uint64 searchWork = 0;

	for (;;)
		{

		searchWork += extents.size ();

		if (searchWork > kMaxSearchWork)
			{
			LogCompactionSkipped ("compaction search is too large");
			return;
			}

		bool anyDead = false;

		rewriteIFD [0] = rewriteIFD [1] = rewriteIFD [2] = false;

		movedValues.clear ();

		movedTables.clear ();

		uint64 firstMoved = length;

		uint64 firstMovedEnd = length;

		for (const TailExtent &extent : extents)
			{

			const dng_update_extent &e = extent.fExtent;

			if (e.fOffset < tail)
				{

				if (e.End () > tail)
					{
					LogCompactionSkipped ("extent straddles the tail");
					return;
					}

				continue;

				}

			if (extent.fKind == kExtentDead)
				{
				anyDead = true;
				continue;
				}

			// Only movable extents remain at or after the tail.

			if (e.fOffset < firstMoved)
				{
				firstMoved	  = e.fOffset;
				firstMovedEnd = e.End ();
				}

			if (extent.fIsTable)
				{

				movedTables.push_back (&extent);

				rewriteIFD [0] = true;

				}

			else if (extent.fTagCode == 0)
				rewriteIFD [extent.fIFD] = true;

			else
				{

				if (e.fCount > 0xFFFFFFFF)
					{
					LogCompactionSkipped ("value too large to move");
					return;
					}

				movedValues.push_back (&extent);

				rewriteIFD [0] = true;

				}

			}

		if (!anyDead || tail >= length)
			{
			LogCompactionSkipped ("no dead space in the tail");
			return;
			}

		// EXIF or GPS moving changes IFD0's pointer, so IFD0 is rewritten
		// too.

		if (rewriteIFD [1] || rewriteIFD [2])
			rewriteIFD [0] = true;

		// Moving a table rewrites the whole index at new positions, so the
		// index values are written fresh rather than copied.

		if (!movedTables.empty ())
			{

			auto isIndexValue = [] (const TailExtent *value)
				{

				const uint32 code = value->fTagCode;

				return code == tcBigTableDigests ||
					   code == tcBigTableOffsets ||
					   code == tcBigTableByteCounts;

				};

			movedValues.erase (std::remove_if (movedValues.begin (),
											   movedValues.end (),
											   isIndexValue),
							   movedValues.end ());

			}

		auto byOffset = [] (const TailExtent *a, const TailExtent *b)
			{
			return a->fExtent.fOffset < b->fExtent.fOffset;
			};

		std::sort (movedValues.begin (), movedValues.end (), byOffset);
		std::sort (movedTables.begin (), movedTables.end (), byOffset);

		newEnd = tail;

		for (const TailExtent *value : movedValues)
			newEnd = AlignUp2 (newEnd) + value->fExtent.fCount;

		for (const TailExtent *table : movedTables)
			newEnd = AlignUp2 (newEnd) + table->fExtent.fCount;

		if (!movedTables.empty ())
			{

			for (uint32 k = 0; k < 3; k++)
				{

				const uint64 bytes = indexCounts [k] * TagTypeSize (indexTypes [k]);

				if (bytes > updater.InlineLimit ())
					newEnd = AlignUp2 (newEnd) + bytes;

				}

			}

		for (uint32 i : { 1u, 2u, 0u })
			{

			if (rewriteIFD [i])
				newEnd = AlignUp2 (newEnd) + ifds [i]->ByteCount (updater);

			}

		if (newEnd < length && newEnd <= firstMoved)
			break;

		if (firstMoved >= length)
			{
			LogCompactionSkipped ("moved items do not fit below their sources");
			return;
			}

		tail = firstMovedEnd;

		}

	#if qLogDNGUpdateMetadata

	LogPrint ("DNGUpdateMetadata: Compacting tail, length = %llu, tail = %llu, "
			  "new length = %llu\n",
			  (unsigned long long) length,
			  (unsigned long long) tail,
			  (unsigned long long) newEnd);

	#endif

	// Read the moved values before writing anything.

	std::vector<std::unique_ptr<dng_memory_block> > valueData;

	for (const TailExtent *value : movedValues)
		{

		std::unique_ptr<dng_memory_block> block
			(host.Allocate ((uint32) value->fExtent.fCount));

		stream.SetReadPosition (value->fExtent.fOffset);

		stream.Get (block->Buffer (), block->LogicalSize ());

		valueData.push_back (std::move (block));

		}

	uint64 oldIFDOffset [3];
	uint32 oldIFDBytes  [3];

	for (uint32 i = 0; i < 3; i++)
		{
		oldIFDOffset [i] = ifds [i]->Offset ();
		oldIFDBytes  [i] = ifds [i]->ByteCount (updater);
		}

	// Write the new copies into dead space. The committed file does not
	// reference any of it yet.

	updater.SetAppendCursor (tail);

	for (size_t j = 0; j < movedValues.size (); j++)
		{

		dng_tag_updater &tag = updater.IFD0 ().RequiredTag (movedValues [j]->fTagCode);

		(void) tag.PrepareToSet (updater,
								 tag.fTagType,
								 tag.fTagCount,
								 false);

		stream.Put (valueData [j]->Buffer (),
					valueData [j]->LogicalSize ());

		}

	// Copy the moved tables, in chunks. Each destination lies below every
	// source, so no committed byte is overwritten.

	std::map<dng_fingerprint, uint64> newTableOffsets;

	if (!movedTables.empty ())
		{

		const uint32 kChunk = 1024 * 1024;

		AutoPtr<dng_memory_block> buffer (host.Allocate (kChunk));

		for (const TailExtent *table : movedTables)
			{

			updater.PrepareToAppend (table->fExtent.fCount);

			const uint64 destination = stream.Position ();

			for (uint64 done = 0; done < table->fExtent.fCount; )
				{

				const uint32 chunk = (uint32) Min_uint64 (kChunk,
														  table->fExtent.fCount - done);

				stream.SetReadPosition (table->fExtent.fOffset + done);

				stream.Get (buffer->Buffer (), chunk);

				stream.SetWritePosition (destination + done);

				stream.Put (buffer->Buffer (), chunk);

				done += chunk;

				}

			for (const dng_fingerprint &digest : table->fTableDigests)
				newTableOffsets [digest] = destination;

			}

		}

	// Rewrite the index with the new offsets, all three arrays at new
	// positions (or inline), in index order.

	std::vector<std::pair<uint64, uint64> > oldIndexValues;

	if (!movedTables.empty ())
		{

		for (uint32 k = 0; k < 3; k++)
			{

			dng_tag_updater &tag = updater.IFD0 ().RequiredTag (indexTags [k]);

			if (tag.TagSize () > updater.InlineLimit ())
				oldIndexValues.emplace_back (tag.fTagOffset, tag.TagSize ());

			const bool isInline = tag.PrepareToSet (updater,
													indexTypes [k],
													indexCounts [k],
													false);

			uint32 j = 0;

			for (const auto &entry : index.Map ())
				{

				auto moved = newTableOffsets.find (entry.first);

				const uint64 offset = (moved != newTableOffsets.end ())
									? moved->second
									: entry.second.fTableOffset;

				switch (k)
					{

					case 0:
						{
						stream.Put (entry.first.Data (),
									dng_fingerprint::kDNGFingerprintSize);
						break;
						}

					case 1:
						{

						if (indexTypes [1] == ttLong8)
							{

							if (isInline)
								tag.fTagValue64 = offset;
							else
								stream.Put_uint64 (offset);

							}

						else
							{

							if (isInline)
								tag.fTagValue32 [j] = (uint32) offset;
							else
								stream.Put_uint32 ((uint32) offset);

							}

						break;

						}

					default:
						{

						if (isInline)
							tag.fTagValue32 [j] = entry.second.fTableSize;
						else
							stream.Put_uint32 (entry.second.fTableSize);

						break;

						}

					}

				j++;

				}

			}

		}

	const uint32 pointerTags [3] = { 0, tcExifIFD, tcGPSInfo };

	for (uint32 i : { 1u, 2u })
		{

		if (!rewriteIFD [i])
			continue;

		updater.WriteIFDAtAppendPosition (*ifds [i]);

		if (updater.BigTIFF ())
			{

			uint64 offset64 = ifds [i]->Offset ();

			updater.IFD0 ().UpdateTag (updater,
									   pointerTags [i],
									   ttLong8,
									   1,
									   &offset64);

			}

		else
			{

			uint32 offset32 = (uint32) ifds [i]->Offset ();

			updater.IFD0 ().UpdateTag (updater,
									   pointerTags [i],
									   ttLong,
									   1,
									   &offset32);

			}

		}

	if (rewriteIFD [0])
		{

		updater.IFD0 ().SortTags ();

		updater.WriteIFDAtAppendPosition (updater.IFD0 ());

		}

	stream.Flush ();

	// Commit: switch the header to the new IFD0. Before this point a failure
	// leaves the committed file as it was.

	if (rewriteIFD [0])
		{

		updater.WriteIFD0OffsetToHeader ();

		stream.Flush ();

		}

	updater.DisableTruncateOnFailure ();

	stream.SetLength (newEnd);

	stream.Flush ();

	// Zero the abandoned index values that lie below the old tail. (Those
	// at or after it were truncated.)

	for (const auto &range : oldIndexValues)
		{

		if (range.first + range.second <= tail)
			{

			stream.SetWritePosition (range.first);

			stream.PutZeros (range.second);

			}

		}

	// Zero the abandoned IFD blocks that lie below the new end.

	for (uint32 i = 0; i < 3; i++)
		{

		if (rewriteIFD [i] &&
			oldIFDBytes [i] &&
			oldIFDOffset [i] + oldIFDBytes [i] <= tail)
			{

			stream.SetWritePosition (oldIFDOffset [i]);

			stream.PutZeros (oldIFDBytes [i]);

			}

		}

	stream.Flush ();

	}

/*****************************************************************************/

bool DNGReadBigTableIndex (dng_host &host,
						   dng_stream &stream,
						   dng_big_table_index &index,
						   dng_big_table_group_index &groupIndex)
	{

	index		= dng_big_table_index ();
	groupIndex	= dng_big_table_group_index ();

	try
		{

		dng_file_updater updater (host, stream);

		// Read only: never resize the stream.

		updater.DisableTruncateOnFailure ();

		updater.ParseHeader ();

		updater.IFD0 ().ParseBigTableIndex (updater, index);

		updater.IFD0 ().ParseBigTableGroupIndex (updater, groupIndex);

		return true;

		}

	catch (const dng_exception &except)
		{

		if (host.IsTransientError (except.ErrorCode ()))
			throw;

		}

	index		= dng_big_table_index ();
	groupIndex	= dng_big_table_group_index ();

	return false;

	}

/*****************************************************************************/

void DNGUpdateMetadata (dng_host &host,
						dng_stream &stream,
						const dng_negative &negative,
						const dng_metadata &metadata,
						bool pruneUnreferencedBigTables)
	{

	// CR-4207190: Everything a reader can reach through the file's TIFF
	// structure is protected from being reclaimed as a dropped big table.
	// Collected before the updater parses, since it moves the stream position.
	//
	// Pruning also relocates every changed IFD0, EXIF, or GPS directory and
	// zeroes the old one, which is safe only when nothing else references
	// it (for example, another page sharing the EXIF directory). The walk
	// checks that, so when it cannot account for the whole file, the update
	// proceeds without pruning, exactly as before.

	std::vector<dng_update_extent> protectedExtents;

	// The walk's extents alone: bytes referenced from outside IFD0, EXIF,
	// and GPS (sorted and coalesced). Old values of those IFDs may share
	// them, so they are never zeroed.

	std::vector<std::pair<uint64, uint64> > readerRanges;

	bool canReclaim = false;

	if (pruneUnreferencedBigTables)
		{

		const std::set<uint64> updaterIFDs = CollectUpdaterIFDOffsets (host,
																	   stream);

		canReclaim = CollectReaderExtents (stream,
										   updaterIFDs,
										   protectedExtents);

		// CR-4208475 U-M2: Copy the extents only after a complete walk, and
		// treat an allocation failure while copying as "cannot prune" too.

		if (canReclaim)
			{

			try
				{

				for (const dng_update_extent &extent : protectedExtents)
					readerRanges.emplace_back (extent.fOffset, extent.fCount);

				}

			catch (const std::bad_alloc &)
				{
				canReclaim = false;
				}

			}

		if (!canReclaim)
			{

			#if qLogDNGUpdateMetadata

			LogPrint ("DNGUpdateMetadata: Not pruning, file structure not "
					  "fully accounted for\n");

			#endif

			pruneUnreferencedBigTables = false;

			protectedExtents.clear ();

			readerRanges.clear ();

			}

		}

	// Space the committed update no longer references, for tail compaction.

	std::vector<std::pair<uint64, uint64> > deadRanges;

		{
	
		dng_file_updater updater (host, stream);
		
		// Read header and IFDs.

		updater.ParseHeader ();

		// CR-4208475 U-C3: On pruning saves, the walk found the storage that
		// other owners use, so in-place writes must avoid it too, not just
		// the final zeroing. readerRanges is sorted, coalesced, and outlives
		// the updater.

		if (!readerRanges.empty ())
			{
			updater.SetExternalRanges (readerRanges);
			}

		if (pruneUnreferencedBigTables)
			{

			CollectUpdaterExtents (updater, protectedExtents);

			}
		
		// Clean up metadata for update.
		
		AutoPtr<dng_metadata> updatedMetadata (metadata.Clone (host.Allocator ()));
		
		CleanUpMetadataForUpdate (host,
								  *updatedMetadata,
								  !updater.IsDNG ());
		
		// Some DNG files do not contain a RawDataUniqueID field,
		// Add tag with the computed value we are using.
		
		if (updater.IsDNG ())
			{
		
			dng_fingerprint rawDataUniqueID = negative.BaseRawDataUniqueID ();
			
			if (rawDataUniqueID.IsValid ())
				{
				
				updater.IFD0 ().UpdateTag (updater,
										   tcRawDataUniqueID,
										   ttByte,
										   16,
										   rawDataUniqueID.Data ());
																						 
				}
			
			}

		// Serialize the XMP first: with pruning, the text that is written
		// decides which big tables are still referenced.

		AutoPtr<dng_memory_block> xmpBlock;

		if (updatedMetadata->GetXMP ())
			{
			
			uint32 existingSize = 0;
			
			if (updater.IFD0 ().HasTag (tcXMP))
				{
				
				const dng_tag_updater &xmpTag (updater.IFD0 ().ExistingTag (tcXMP));
				
				// CR-4209661 T-M4: Only reuse the existing packet size when the
				// old XMP value actually lies within the original file.

				if (xmpTag.fExtentValid &&
					xmpTag.TagSize () <= 0xFFFFFFFF)
					{
					existingSize = (uint32) xmpTag.TagSize ();
					}
				
				}
				
			xmpBlock.Reset (updatedMetadata->GetXMP ()->Serialize (true,
																	existingSize));

			}

		// Do we have big tables to embed, or unreferenced ones to prune?

		const bool haveNewTables = !metadata.BigTableDictionary ().IsEmpty ();
		
		if (haveNewTables || pruneUnreferencedBigTables)
			{
			
			// Read in existing big table index, if any.
			
			dng_big_table_index bigTableIndex;
			
			updater.IFD0 ().ParseBigTableIndex (updater, bigTableIndex);

			// Read in existing big table group index, if any.
			
			dng_big_table_group_index groupIndex;
			
			updater.IFD0 ().ParseBigTableGroupIndex (updater,
													 groupIndex);

			const dng_ifd_updater &ifd0 = updater.IFD0 ();

			const bool canPrune = pruneUnreferencedBigTables &&
								  xmpBlock.Get () &&
								  ifd0.BigTableIndexIsComplete (bigTableIndex) &&
								  ifd0.BigTableGroupIndexIsComplete (groupIndex);
				
			// Write any new big tables to file and add to index.
			
			bool indexDirty = false;
			
			for (auto it = metadata.BigTableDictionary ().Map ().cbegin ();
				 it != metadata.BigTableDictionary ().Map ().cend ();
				 ++it)
				{
				
				const dng_fingerprint &fingerprint = it->first;
				
				if (!bigTableIndex.HasEntry (fingerprint))
					{
					
					const dng_ref_counted_block &block = it->second;
			
					uint32 blockSize = block.LogicalSize ();
					
					updater.PrepareToAppend (blockSize);
								
					uint64 blockOffset = stream.Position ();
										
					stream.Put (block.Buffer (), blockSize);
					
					#if qLogDNGUpdateMetadata
					
					LogPrint ("DNGUpdateMetadata: Adding big table <%s>, size = %u, offset = %llu\n",
							  dng_xmp::EncodeFingerprint (fingerprint).Get (),
							  blockSize,
							  (unsigned long long) blockOffset);

					#endif
					
					bigTableIndex.AddEntry (fingerprint,
											blockSize,
											blockOffset);
					
					indexDirty = true;
			
					}
					
				}

			// Write any new groups to the group index.

			bool groupIndexDirty = false;
			
			for (const auto &group : metadata.BigTableGroupIndex ().Map ())
				{
				
				const auto &groupDigest = group.first;
				
				const auto &instanceDigest = group.second;
				
				if (!groupIndex.HasEntry (groupDigest))
					{

					// Also check that the group refers to an existing instance.

					if (bigTableIndex.HasEntry (instanceDigest))
						{

						groupIndex.AddEntry (groupDigest,
											 instanceDigest);

						groupIndexDirty = true;

						}

					}

				} // for all groups

			// CR-4207190: Drop tables and groups the update no longer
			// references.

			if (canPrune)
				{

				const size_t tableCount = bigTableIndex.Map ().size ();
				const size_t groupCount = groupIndex.Map ().size ();

				PruneUnreferencedBigTables (updater,
											metadata,
											*xmpBlock,
											protectedExtents,
											canReclaim,
											bigTableIndex,
											groupIndex,
											indexDirty,
											groupIndexDirty);

				// Dropping entries shrinks the index tags, and so IFD0. Keep
				// that update atomic at the header write by appending changed
				// IFDs instead of rewriting them in place; compaction then
				// reclaims the space. Saves that drop nothing update IFDs in
				// place, as before.

				if (bigTableIndex.Map ().size () < tableCount ||
					groupIndex.Map ().size () < groupCount)
					{
					updater.SetAppendChangedIFDs (true);
					}

				}

			// Write updated indexes back to ifd if dirty.
			
			if (indexDirty)
				{
				
				updater.IFD0 ().WriteBigTableIndex (updater,
													bigTableIndex);
											 
				}
			
			if (groupIndexDirty)
				{
				
				updater.IFD0 ().WriteBigTableGroupIndex (updater,
														 groupIndex);
											 
				}

			}
			
		// Update XMP.
		
		if (xmpBlock.Get ())
			{
			
			updater.IFD0 ().UpdateTag (updater,
									   tcXMP,
									   ttByte,
									   xmpBlock->LogicalSize (),
									   xmpBlock->Buffer (),
									   xmpBlock->LogicalSize () == 0);
				
			}
			
		// Update IPTC.
		
		updater.IFD0 ().UpdateTag (updater,
								   tcIPTC_NAA,
								   ttLong,
								   updatedMetadata->IPTCLength () >> 2,
								   updatedMetadata->IPTCData (),
								   updatedMetadata->IPTCLength () == 0);
			  
		// Update IPTC Digest inside Adobe data, if preset.
		
			{
			
			dng_fingerprint iptcDigest;
			
			if (updatedMetadata->IPTCLength ())
				{
				
				iptcDigest = updatedMetadata->IPTCDigest ();
				
				}
			
			updater.IFD0 ().UpdateAdobeData (updater,
											 iptcDigest);

			}
				
		// Update the EXIF/GPS metadata.
		
		if (updatedMetadata->GetExif ())
			{
		
			updater.UpdateEXIF (*updatedMetadata->GetExif ());
			
			}
	  
		// Update orientation tag.
		
			{
			
			uint16 orientation = (uint16) negative.ComputeOrientation (*updatedMetadata).GetTIFF ();
			
			updater.IFD0 ().UpdateShortTag (updater,
											tcOrientation,
											orientation);
		 
			}
			
		// Update any modified IFDs.
		
		updater.UpdateHeader ();
		
		// Zero now unused data.

		// CR-4208475 U-C3: A pending zero range can still be in use: the old
		// copy of a directory or value that another directory or tag of
		// IFD0, EXIF, or GPS still uses, such as aliased directories or a
		// shared value. So on every save, keep any range that overlaps the
		// final directories or their values, and with pruning, anything else
		// a reader can reach. Only the ranges zeroed reach deadRanges.

			{

			std::vector<dng_update_extent> live;

			CollectUpdaterExtents (updater, live);

			for (const auto &range : readerRanges)
				AddUpdateExtent (live, range.first, range.second);

			CoalesceUpdateExtents (live, 0);

			std::vector<std::pair<uint64, uint64> > liveRanges;

			liveRanges.reserve (live.size ());

			for (const dng_update_extent &extent : live)
				liveRanges.emplace_back (extent.fOffset, extent.fCount);

			updater.DropZeroRangesOverlapping (liveRanges);

			}
		
		updater.ApplyZeroRanges ();

		if (pruneUnreferencedBigTables)
			updater.CopyZeroRanges (deadRanges);

		}

	// CR-4207190: The update has committed. Reclaim the dead space at the
	// end of the file, if it can be done safely. This runs even when this
	// update freed nothing, to reclaim zeroed space earlier saves left.

	if (pruneUnreferencedBigTables)
		CompactUpdatedFileTail (host, stream, deadRanges);
	
	}

/*****************************************************************************/
