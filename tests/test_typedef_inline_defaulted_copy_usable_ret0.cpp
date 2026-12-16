// The defaulted copy of a typedef inline aggregate stays usable when every
// subobject copy is usable, and it must actually copy mixed-width members.
// User-provided, defaulted and implicit subobject copies all count as usable.
struct WideCopyable {
	unsigned long long wide;
	unsigned short narrow;
	WideCopyable() : wide(0), narrow(0) {}
	WideCopyable(const WideCopyable& other) : wide(other.wide), narrow(other.narrow) {}
};

using WideCopyableAlias = WideCopyable;

struct DefaultedInner {
	unsigned int tag;
	WideCopyable value;
	DefaultedInner() : tag(0), value() {}
	DefaultedInner(const DefaultedInner&) = default;
};

typedef struct UsableAgg {
	unsigned char head;
	DefaultedInner inner;
	UsableAgg() : head(0), inner() {}
	UsableAgg(const UsableAgg&) = default;
} UsableAgg;

typedef struct AliasAgg {
	unsigned short head;
	WideCopyableAlias value;
	AliasAgg() : head(0), value() {}
	AliasAgg(const AliasAgg&) = default;
} AliasAgg;

typedef struct ReorderedAgg {
	ReorderedAgg(const ReorderedAgg&) = default;
	unsigned int head;
	WideCopyable value;
	ReorderedAgg() : head(0), value() {}
} ReorderedAgg;

template <typename T>
struct Box {
	unsigned short tag;
	T value;
	Box() : tag(0), value() {}
	Box(const Box&) = default;
};

typedef struct TemplatedUsableAgg {
	unsigned char head;
	Box<WideCopyable> inner;
	TemplatedUsableAgg() : head(0), inner() {}
	TemplatedUsableAgg(const TemplatedUsableAgg&) = default;
} TemplatedUsableAgg;

int main() {
	const bool usable = __is_constructible(UsableAgg, const UsableAgg&);
	const bool alias_usable = __is_constructible(AliasAgg, const AliasAgg&);
	const bool reordered_usable = __is_constructible(ReorderedAgg, const ReorderedAgg&);
	const bool template_usable = __is_constructible(TemplatedUsableAgg, const TemplatedUsableAgg&);
	UsableAgg source;
	source.head = 7;
	source.inner.tag = 11;
	source.inner.value.wide = 1234567ULL;
	source.inner.value.narrow = 13;
	UsableAgg copy(source);
	AliasAgg alias_source;
	alias_source.value.wide = 99ULL;
	AliasAgg alias_copy(alias_source);
	return usable && alias_usable && reordered_usable && template_usable &&
		copy.head == 7 && copy.inner.tag == 11 && copy.inner.value.wide == 1234567ULL && copy.inner.value.narrow == 13 &&
		alias_copy.value.wide == 99ULL ? 0 : 1;
}
