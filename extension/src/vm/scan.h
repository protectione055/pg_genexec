#ifndef GENEXEC_SCAN_H
#define GENEXEC_SCAN_H

#include "access/tableam.h"
#include "vm.h"

typedef struct GenDeformStep
{
	int16		len;
	char		align;
	int			col;
} GenDeformStep;

typedef struct GenScan
{
	TableScanDesc scan;
	TupleDesc	desc;
	Datum	   *values;
	bool	   *nulls;
	int			offsets[GEN_MAX_COLS];
	const char **packed;
	bool		fixed;
	GenDeformStep *steps;
	int			short_start;
	int			short_offsets[6];
	int			short_date;
	int32		date_min;
	int32		date_max;
	bool		short_layout;
} GenScan;

extern void gen_scan_begin(GenScan *scan, Relation rel, Snapshot snapshot,
						   const GenProgram *program, ParallelTableScanDesc parallel);
extern void gen_scan_end(GenScan *scan);
extern void gen_scan_next(GenScan *scan, ColBatch *batch, const GenProgram *program);

#endif
