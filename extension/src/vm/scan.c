#include "postgres.h"

#include "access/heapam.h"
#include "access/tupmacs.h"
#include "catalog/pg_type_d.h"
#include "miscadmin.h"
#include "pgstat.h"
#include "storage/bufmgr.h"
#include "utils/rel.h"

#include "scan.h"
#include "fixed_vm.h"

int64
gen_int_value(Oid type, Datum datum)
{
	switch (type)
	{
		case INT2OID:
			return DatumGetInt16(datum);
		case INT4OID:
		case DATEOID:
			return DatumGetInt32(datum);
		default:
			return DatumGetInt64(datum);
	}
}

/*
 * Specialize a heap layout with a fixed prefix followed by six packed
 * varlenas and a date. The short headers give the date offset with one pass.
 */
static void
prepare_short_layout(GenScan *scan, const GenProgram *program)
{
	const GenFixed *fixed = &program->fixed;
	int			first = program->max_attno - 7;
	int			last = program->max_attno - 1;
	int			offset = 0;
	int64		min = PG_INT32_MIN;
	int64		max = PG_INT32_MAX;

	scan->short_layout = false;
	if (first < 0 || scan->steps[last].len != sizeof(int32) ||
		scan->steps[last].align != TYPALIGN_INT ||
		scan->steps[last].col < 0 || fixed->cols[scan->steps[last].col].type != DATEOID)
		return;
	scan->short_date = scan->steps[last].col;
	for (int i = 0; i < first; i++)
	{
		const GenDeformStep *step = &scan->steps[i];

		if (step->len < 1 || step->col >= 0)
			return;
		offset = att_align_nominal(offset, step->align);
		offset += step->len;
	}
	for (int i = first; i < last; i++)
	{
		if (scan->steps[i].len != -1)
			return;
		scan->short_offsets[i - first] = scan->steps[i].col;
	}
	for (int i = 0; i < fixed->nfilters; i++)
	{
		const GenFixedFilter *f = &fixed->filters[i];

		if (f->col != scan->short_date)
			continue;
		switch (f->cmp)
		{
			case GEN_GE: min = Max(min, f->value); break;
			case GEN_GT: min = Max(min, f->value + 1); break;
			case GEN_LE: max = Min(max, f->value); break;
			case GEN_LT: max = Min(max, f->value - 1); break;
			case GEN_EQ: min = Max(min, f->value); max = Min(max, f->value); break;
			case GEN_NE: return;
		}
	}
	if (min > max)
		return;
	scan->short_start = offset;
	scan->date_min = min;
	scan->date_max = max;
	scan->short_layout = true;
}

void
gen_scan_begin(GenScan *scan, Relation rel, Snapshot snapshot,
			   const GenProgram *program, ParallelTableScanDesc parallel)
{
	int			offset = 0;

	scan->desc = RelationGetDescr(rel);
	scan->scan = parallel ? table_beginscan_parallel(rel, parallel) :
		table_beginscan_strat(rel, snapshot, 0, NULL, true, false);
	scan->values = palloc_array(Datum, scan->desc->natts);
	scan->nulls = palloc_array(bool, scan->desc->natts);
	scan->packed = palloc_array(const char *, MaxHeapTuplesPerPage);
	scan->steps = NULL;
	if (program->fixed.naggs)
	{
		scan->fixed = false;
		scan->steps = palloc_array(GenDeformStep, program->max_attno);
		for (int i = 0; i < program->max_attno; i++)
		{
			Form_pg_attribute attr = TupleDescAttr(scan->desc, i);
			GenDeformStep *step = &scan->steps[i];

			step->len = attr->attlen;
			step->align = attr->attalign;
			step->col = -1;
			for (int j = 0; j < program->ncols; j++)
				if (program->cols[j].attno == i + 1)
					step->col = j;
		}
		prepare_short_layout(scan, program);
		return;
	}
	scan->fixed = true;
	for (int i = 0; i < program->max_attno; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(scan->desc, i);

		if (attr->attlen < 1 || attr->attisdropped)
		{
			scan->fixed = false;
			break;
		}
		offset = att_align_nominal(offset, attr->attalign);
		for (int j = 0; j < program->ncols; j++)
			if (program->cols[j].attno == i + 1)
				scan->offsets[j] = offset;
		offset += attr->attlen;
	}
}

void
gen_scan_end(GenScan *scan)
{
	table_endscan(scan->scan);
}

static pg_attribute_always_inline bool
unpack_decimal(GenScan *scan, ColBatch *batch, const GenProgram *program,
			   int row, HeapTupleHeader header)
{
	const GenFixed *fixed = &program->fixed;
	Datum		projected[GEN_MAX_COLS];
	uint32		present = (1U << fixed->ncols) - 1;
	uint32		decoded = 0;

	if (!(header->t_infomask & HEAP_HASNULL) &&
		HeapTupleHeaderGetNatts(header) >= program->max_attno)
	{
		const char *data = (const char *) header + header->t_hoff;
		Size		off = 0;

		if (scan->short_layout)
		{
			const char *ptr = data + scan->short_start;
			const char *vars[6];
			int32		date;

#define ADVANCE_SHORT(i) \
			do { \
				if (unlikely(!VARATT_IS_1B(ptr) || VARATT_IS_1B_E(ptr))) \
					goto generic_layout; \
				vars[i] = ptr; \
				ptr += VARSIZE_1B(ptr); \
			} while (0)
			ADVANCE_SHORT(0);
			ADVANCE_SHORT(1);
			ADVANCE_SHORT(2);
			ADVANCE_SHORT(3);
			ADVANCE_SHORT(4);
			ADVANCE_SHORT(5);
#undef ADVANCE_SHORT
			memcpy(&date, data + INTALIGN(ptr - data), sizeof(date));
			if (date < scan->date_min || date > scan->date_max)
				return false;
			projected[scan->short_date] = Int32GetDatum(date);
			for (int i = 0; i < 6; i++)
				if (scan->short_offsets[i] >= 0)
					projected[scan->short_offsets[i]] = PointerGetDatum(vars[i]);
			goto decode;
		}

generic_layout:
		for (int i = 0; i < program->max_attno; i++)
		{
			const GenDeformStep *step = &scan->steps[i];

			if (step->len < 0)
				off = att_align_pointer(off, step->align, step->len, data + off);
			else
				off = att_align_nominal(off, step->align);
			if (step->col >= 0)
			{
				if (step->len == sizeof(int32))
				{
					int32		value;

					memcpy(&value, data + off, sizeof(value));
					projected[step->col] = Int32GetDatum(value);
				}
				else
					projected[step->col] = PointerGetDatum(data + off);
			}
			off = att_addlength_pointer(off, step->len, data + off);
		}
	}
	else
	{
		HeapTupleData tuple = {.t_data = header};

		heap_deform_tuple(&tuple, scan->desc, scan->values, scan->nulls);
		for (int i = 0; i < fixed->ncols; i++)
		{
			int			att = fixed->cols[i].attno - 1;

			if (scan->nulls[att])
				present &= ~(1U << i);
			projected[i] = scan->values[att];
		}
	}

	/* A date predicate can discard rows before decoding their decimal digits. */
	for (int i = 0; i < fixed->nfilters; i++)
	{
		const GenFixedFilter *f = &fixed->filters[i];

		if (fixed->cols[f->col].type == DATEOID &&
			(!(present & (1U << f->col)) ||
			 !gen_fixed_compare(f->cmp, DatumGetInt32(projected[f->col]), f->value)))
			return false;
	}

decode:
	/* Delay decoding scalar inputs until their fixed-point filters pass. */
	if (!fixed->ngroups)
		for (int i = 0; i < fixed->nfilters; i++)
		{
			const GenFixedFilter *f = &fixed->filters[i];
			const GenFixedColumn *col = &fixed->cols[f->col];
			uint32		bit = 1U << f->col;
			int64		value;

			if (col->type != NUMERICOID)
				continue;
			if (!(present & bit))
				return false;
			if (decoded & bit)
				value = batch->values[f->col][row];
			else
			{
				if (!gen_fixed_decode(NUMERICOID, DatumGetPointer(projected[f->col]),
									  col->scale, true, &value))
				{
					batch->failed = true;
					return false;
				}
				batch->values[f->col][row] = value;
				decoded |= bit;
			}
			if (!gen_fixed_compare(f->cmp, value, f->value))
				return false;
		}
	if (present != (1U << fixed->ncols) - 1)
	{
		batch->all_present = false;
		batch->present[row] = present;
	}
	for (int i = 0; i < fixed->ncols; i++)
	{
		const GenFixedColumn *col = &fixed->cols[i];
		int64		value = 0;

		if (decoded & (1U << i))
			continue;
		if (present & (1U << i))
		{
			if (col->type == DATEOID)
				value = DatumGetInt32(projected[i]);
			else if (!gen_fixed_decode(col->type, DatumGetPointer(projected[i]),
									   col->scale, true, &value))
			{
				batch->failed = true;
				return false;
			}
		}
		batch->values[i][row] = value;
	}
	return true;
}

static inline bool
unpack(GenScan *scan, ColBatch *batch, const GenProgram *program, int row,
	   HeapTupleHeader header, uint32 all_present, int begin, bool *all_packed)
{
	uint32		present = all_present;

	if (program->fixed.naggs)
	{
		return unpack_decimal(scan, batch, program, row, header);
	}
	if (scan->fixed && !(header->t_infomask & HEAP_HASNULL) &&
		HeapTupleHeaderGetNatts(header) >= program->max_attno)
		scan->packed[row - begin] = (const char *) header + header->t_hoff;
	else
	{
		HeapTupleData tuple = {.t_data = header};

		scan->packed[row - begin] = NULL;
		*all_packed = false;
		heap_deform_tuple(&tuple, scan->desc, scan->values, scan->nulls);
		for (int col = 0; col < program->ncols; col++)
		{
			int			att = program->cols[col].attno - 1;

			if (scan->nulls[att])
			{
				present &= ~(((uint32) 1) << col);
				batch->values[col][row] = 0;
			}
			else
				batch->values[col][row] = gen_int_value(program->cols[col].type,
													  scan->values[att]);
		}
		if (present != all_present)
		{
			batch->present[row] = present;
			batch->all_present = false;
		}
	}
	return true;
}

#define PROJECT_WIDTH(type) \
	do { \
		for (int i = first; i < end; i++) \
			if (all_packed || scan->packed[i - first]) \
			{ \
				type value; \
				memcpy(&value, scan->packed[i - first] + off, sizeof(value)); \
				batch->values[col][i] = value; \
			} \
	} while (0)

/* Consume packed pointers while their source page is still pinned. */
static inline void
project_page(GenScan *scan, ColBatch *batch, const GenProgram *program, int first, int end, bool all_packed)
{
	if (!scan->fixed)
		return;
	for (int col = 0; col < program->ncols; col++)
	{
		int off = scan->offsets[col];

		switch (program->cols[col].type)
		{
			case INT2OID:
				PROJECT_WIDTH(int16);
				break;
			case INT4OID:
			case DATEOID:
				PROJECT_WIDTH(int32);
				break;
			default:
				PROJECT_WIDTH(int64);
				break;
		}
	}
}

#undef PROJECT_WIDTH

void
gen_scan_next(GenScan *scan, ColBatch *batch, const GenProgram *program)
{
	HeapScanDesc heap = (HeapScanDesc) scan->scan;
	Relation	rel = scan->scan->rs_rd;
	int			row = 0;
	int			extra = 0;
	int			written = 0;
	uint32		all_present = (((uint32) 1) << program->ncols) - 1;

	CHECK_FOR_INTERRUPTS();
	batch->all_present = true;
	batch->failed = false;
	memset(batch->present, 0xff, sizeof(batch->present));
	while (row < GEN_BATCH_ROWS)
	{
		HeapTuple	first = heap_getnext(scan->scan, ForwardScanDirection);
		int			begin = row;
		bool		all_packed = true;

		if (!first)
			break;
		written += unpack(scan, batch, program, written, first->t_data,
						  all_present, begin, &all_packed);
		row++;
		if (scan->scan->rs_flags & SO_ALLOW_PAGEMODE)
		{
			Page		page = BufferGetPage(heap->rs_cbuf);
			int			next = heap->rs_cindex + 1;
			int			count = Min(GEN_BATCH_ROWS - row, heap->rs_ntuples - next);

			/*
			 * The heap AM supplies MVCC-visible offsets and retains a pin.
			 * Consume those offsets before handing page advancement back to it.
			 */
			for (int i = 0; i < count; i++)
			{
				ItemId		item = PageGetItemId(page, heap->rs_vistuples[next + i]);

				Assert(ItemIdIsNormal(item));
				written += unpack(scan, batch, program, written,
								  (HeapTupleHeader) PageGetItem(page, item),
								  all_present, begin, &all_packed);
				row++;
			}
			heap->rs_cindex += count;
			extra += count;
		}
		if (all_packed)
			project_page(scan, batch, program, begin, row, true);
		else
			project_page(scan, batch, program, begin, row, false);
	}
	if (extra && pgstat_should_count_relation(rel))
		rel->pgstat_info->counts.tuples_returned += extra;
	batch->nrows = written;
	batch->scanned = row;
}
