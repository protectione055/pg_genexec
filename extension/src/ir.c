#include "postgres.h"

#include "fmgr.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"

#include "ir.h"

static const char *const cmp_names[] = {"eq", "ne", "lt", "le", "gt", "ge"};

const char *
gen_cmp_name(GenCmp cmp)
{
	return cmp_names[cmp];
}

static void
bad_field(const char *field, const char *expected)
{
	ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					errmsg("IR field \"%s\" requires %s", field, expected)));
}

static JsonbValue *
field(JsonbContainer *obj, const char *name)
{
	return getKeyJsonValueFromContainer(obj, name, strlen(name), NULL);
}

static JsonbContainer *
container(JsonbValue *value, const char *name, bool array)
{
	if (!value || value->type != jbvBinary ||
		(array ? !JsonContainerIsArray(value->val.binary.data) :
		 !JsonContainerIsObject(value->val.binary.data)))
		bad_field(name, array ? "an array" : "an object");
	return value->val.binary.data;
}

static const char *
string(JsonbValue *value, const char *name)
{
	if (!value || value->type != jbvString || value->val.string.len == 0)
		bad_field(name, "a nonempty string");
	return pnstrdup(value->val.string.val, value->val.string.len);
}

static const char *
strfield(JsonbContainer *obj, const char *name)
{
	return string(field(obj, name), name);
}

static int64
number(JsonbValue *value, const char *name)
{
	char	   *str;
	int64		result;

	if (!value || value->type != jbvNumeric)
		bad_field(name, "an integer");
	str = DatumGetCString(DirectFunctionCall1(numeric_out,
											  NumericGetDatum(value->val.numeric)));
	if (strchr(str, '.') != NULL)
		bad_field(name, "an integer");
	result = pg_strtoint64(str);
	pfree(str);
	return result;
}

static int
positive(JsonbValue *value, const char *name, int max)
{
	int64		num = number(value, name);

	if (num < 1 || num > max)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("IR field \"%s\" must be between 1 and %d", name, max)));
	return (int) num;
}

static int
array_size(JsonbContainer *array, const char *name, int max)
{
	if (JsonContainerSize(array) > (uint32) max)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("IR field \"%s\" allows at most %d items", name, max)));
	return JsonContainerSize(array);
}

static int
strings(JsonbContainer *obj, const char *name, const char **dest, int max)
{
	JsonbContainer *array = container(field(obj, name), name, true);
	int			count = array_size(array, name, max);

	for (int i = 0; i < count; i++)
		dest[i] = string(getIthJsonbValueFromContainer(array, i), name);
	return count;
}

static bool
same_mask(const char *a, const char *b)
{
	return a && b ? strcmp(a, b) == 0 : a == b;
}

static void
parse_ops(JsonbContainer *root, GenIR *ir)
{
	JsonbContainer *ops = container(field(root, "ops"), "ops", true);
	int			count = array_size(ops, "ops", GEN_MAX_FILTERS + 2);
	const char *mask = NULL;
	const char *key = NULL;

	for (int i = 0; i < count; i++)
	{
		JsonbContainer *obj = container(getIthJsonbValueFromContainer(ops, i),
										"ops item", false);
		const char *op = strfield(obj, "op");
		JsonbValue *input = field(obj, "in_mask");
		const char *in_mask = input && input->type != jbvNull ?
			string(input, "in_mask") : NULL;

		if (i == count - 1 &&
			(strcmp(op, "DirectArrayAgg") == 0 || strcmp(op, "OpenAddrHashAgg") == 0))
		{
			JsonbValue *input_key = field(obj, "key");

			ir->hash = strcmp(op, "OpenAddrHashAgg") == 0;
			ir->size = positive(field(obj, "size"), "size", GEN_MAX_SLOTS);
			ir->value = strfield(obj, "val_col");
			if (strcmp(strfield(obj, "agg"), "sum") != 0)
				bad_field("agg", "sum");
			if (!same_mask(mask, in_mask))
				bad_field("in_mask", "the preceding filter's output mask");
			if (ir->bitpack)
			{
				if (!same_mask(key, string(input_key, "key")))
					bad_field("key", "the BitPack output key");
			}
			else if (!ir->hash || (input_key && input_key->type != jbvNull))
				bad_field("key", "a BitPack output key or an unencoded hash key");
		}
		else if (strcmp(op, "Filter") == 0 && !ir->bitpack &&
				 ir->nfilters < GEN_MAX_FILTERS)
		{
			GenIRFilter *filter = &ir->filters[ir->nfilters++];
			const char *cmp = strfield(obj, "cmp");
			size_t			code = 0;

			while (code < lengthof(cmp_names) && strcmp(cmp, cmp_names[code]) != 0)
				code++;
			if (code == lengthof(cmp_names))
				bad_field("cmp", "eq, ne, lt, le, gt or ge");
			if (!same_mask(mask, in_mask))
				bad_field("in_mask", "the preceding filter's output mask");
			filter->cmp = (GenCmp) code;
			filter->col = strfield(obj, "col");
			filter->param_slot = positive(field(obj, "param_slot"), "param_slot",
										  GEN_MAX_FILTERS);
			filter->in_mask = in_mask;
			filter->out_mask = strfield(obj, "out_mask");
			for (int j = 0; j < ir->nfilters - 1; j++)
				if (same_mask(ir->filters[j].out_mask, filter->out_mask))
					bad_field("out_mask", "a new mask name");
			mask = filter->out_mask;
		}
		else if (strcmp(op, "BitPack") == 0 && !ir->bitpack)
		{
			JsonbContainer *bits = container(field(obj, "bits"), "bits", true);

			ir->bitpack = true;
			ir->npacks = strings(obj, "cols", ir->pack_cols, GEN_MAX_GROUPS);
			if (ir->npacks == 0 || JsonContainerSize(bits) != (uint32) ir->npacks)
				bad_field("bits", "one bit width per packed column");
			for (int j = 0; j < ir->npacks; j++)
				ir->bits[j] = positive(getIthJsonbValueFromContainer(bits, j),
									   "bits", 63);
			key = strfield(obj, "out_key");
		}
		else
			bad_field("ops", "Filters, an optional BitPack, then one aggregate");
	}
	if (!ir->value)
		bad_field("ops", "a final DirectArrayAgg or OpenAddrHashAgg");
}

static void
parse_guards(JsonbContainer *guards, GenIR *ir)
{
	int			count = array_size(guards, "guards", GEN_MAX_COLS + 2);

	for (int i = 0; i < count; i++)
	{
		JsonbContainer *obj = container(getIthJsonbValueFromContainer(guards, i),
										"guard", false);
		const char *type = strfield(obj, "type");

		if (strcmp(type, "schema_version") == 0 && !ir->schema_hash)
		{
			ir->schema_table = strfield(obj, "table");
			ir->schema_hash = strfield(obj, "expected_attnum_hash");
		}
		else if (strcmp(type, "col_range") == 0 && ir->nranges < GEN_MAX_COLS)
		{
			GenIRRange *range = &ir->ranges[ir->nranges++];

			range->col = strfield(obj, "col");
			range->min = number(field(obj, "min"), "min");
			range->max = number(field(obj, "max"), "max");
			if (range->min > range->max)
				bad_field("min", "a value no greater than max");
		}
		else if (strcmp(type, "no_nulls") == 0 && !ir->nnonnull)
			ir->nnonnull = strings(obj, "cols", ir->nonnull, GEN_MAX_COLS);
		else
			bad_field("guards", "a schema_version, column ranges and optional no_nulls");
	}
	if (!ir->schema_hash)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("missing required schema_version guard")));
}

void
gen_parse_ir(Jsonb *json, Jsonb *guards, GenIR *ir)
{
	JsonbContainer *root = &json->root;
	JsonbContainer *params;
	JsonbContainer *emit;
	JsonbValue *embedded;

	memset(ir, 0, sizeof(*ir));
	if (!JB_ROOT_IS_OBJECT(json))
		bad_field("IR", "an object");
	(void) strfield(root, "pipeline_name");
	ir->table = strfield(root, "table");
	ir->ncols = strings(root, "scan_cols", ir->cols, GEN_MAX_COLS);
	params = container(field(root, "params"), "params", true);
	ir->nparams = array_size(params, "params", GEN_MAX_FILTERS);
	for (int i = 0; i < ir->nparams; i++)
	{
		JsonbContainer *obj = container(getIthJsonbValueFromContainer(params, i),
										"params item", false);
		int			slot = positive(field(obj, "slot"), "slot", ir->nparams);

		if (ir->params[slot - 1] || strcmp(strfield(obj, "type"), "int64") != 0)
			bad_field("params", "unique consecutive slots of type int64");
		ir->params[slot - 1] = true;
	}
	parse_ops(root, ir);
	emit = container(field(root, "emit"), "emit", false);
	ir->ngroups = strings(emit, "group_cols", ir->groups, GEN_MAX_GROUPS);
	ir->sum_name = strfield(emit, "agg_col");
	if (field(emit, "non_zero_only") && field(emit, "non_zero_only")->type != jbvBool)
		bad_field("non_zero_only", "a boolean");
	if (!JB_ROOT_IS_ARRAY(guards) || JB_ROOT_IS_SCALAR(guards))
		bad_field("guards", "an array");
	embedded = field(root, "guards");
	if (embedded && compareJsonbContainers(&guards->root,
										   container(embedded, "guards", true)) != 0)
		bad_field("guards", "the same guard array in the IR and SQL argument");
	parse_guards(&guards->root, ir);
}
