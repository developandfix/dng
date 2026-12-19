/*****************************************************************************/
// Copyright 2021 Adobe Systems Incorporated
// All Rights Reserved.
//
// NOTICE:	Adobe permits you to use, modify, and distribute this file in
// accordance with the terms of the Adobe license agreement accompanying it.
/*****************************************************************************/

#ifndef __dng_update_meta__
#define __dng_update_meta__

/*****************************************************************************/

#include "dng_classes.h"

/*****************************************************************************/

class dng_big_table_group_index;
class dng_big_table_index;

/*****************************************************************************/

void CleanUpMetadataForUpdate (dng_host &host,
							   dng_metadata &metadata,
							   bool wantsIPTC);

/*****************************************************************************/

// Updates the metadata of a DNG or TIFF file in place. New big tables in the
// metadata's dictionary are appended to the file.
//
// CR-4207190: When pruneUnreferencedBigTables is true, embedded big tables
// (and big table groups) that the updated metadata no longer references are
// removed from the file's index, and the file's tail is compacted so the
// file shrinks. A table counts as referenced when it is in the metadata's
// dictionary, or when its fingerprint appears anywhere in the serialized XMP
// that is written. A group is kept while its group or instance digest is
// referenced (the metadata's group index is a mapping, not a reference).
// Pass true only when that XMP was fully regenerated from the current
// settings. The default (false) keeps every existing table, as before.

void DNGUpdateMetadata (dng_host &host,
						dng_stream &stream,
						const dng_negative &negative,
						const dng_metadata &metadata,
						bool pruneUnreferencedBigTables = false);

/*****************************************************************************/

// CR-4207190: Reads the big table index and group index currently stored in
// a DNG or TIFF file. A pruning update can drop embedded tables and move live
// ones while the file is open, so code that reads tables from the file should
// use its current index rather than one parsed when the file was opened.
// Returns false, leaving both indexes empty, when the stream is not a TIFF
// file or the index cannot be read. Transient errors are rethrown.

bool DNGReadBigTableIndex (dng_host &host,
						   dng_stream &stream,
						   dng_big_table_index &index,
						   dng_big_table_group_index &groupIndex);

/*****************************************************************************/

#endif	// __dng_update_meta__
	
/*****************************************************************************/
