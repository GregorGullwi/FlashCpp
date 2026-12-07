// A deferred alias to a member-owned specialization must publish its canonical
// target when it materializes, so a later direct use of the same specialization
// and a nested alias over it resolve the same identity. The alias declarations
// below deliberately precede every direct use.
namespace deferred_alias_target {
template<class T>
struct Owner {
	short small;
	T wide;
	template<class U>
	struct Inner {
		U value;
		template<class V>
		struct Deep {
			V value;
		};
	};
};

template<class T> using EarlyAlias = typename Owner<int>::template Inner<T>;
template<class T> using NestedAlias = typename EarlyAlias<short>::template Deep<T>;

void early(EarlyAlias<short>) {}
void direct(typename Owner<int>::template Inner<short>) {}
void wide(EarlyAlias<unsigned long long>) {}
void direct_wide(typename Owner<int>::template Inner<unsigned long long>) {}
void nested(NestedAlias<unsigned long long>) {}
void direct_nested(typename Owner<int>::template Inner<short>::template Deep<unsigned long long>) {}
}

int main() {
	using namespace deferred_alias_target;
	EarlyAlias<short> early_value{9};
	EarlyAlias<unsigned long long> wide_value{11ULL};
	NestedAlias<unsigned long long> nested_value{13ULL};
	typename Owner<int>::template Inner<short> direct_value{7};
	typename Owner<int>::template Inner<unsigned long long> direct_wide_value{5ULL};
	typename Owner<int>::template Inner<short>::template Deep<unsigned long long> direct_nested_value{3ULL};
	int failures = 0;
	failures += sizeof(early_value) != sizeof(Owner<int>::Inner<short>);
	failures += wide_value.value != 11ULL;
	failures += nested_value.value != 13ULL;
	failures += direct_value.value != 7;
	failures += direct_wide_value.value != 5ULL;
	failures += direct_nested_value.value != 3ULL;
	failures += sizeof(early_value) != sizeof(direct_value);
	failures += sizeof(wide_value) != sizeof(direct_wide_value);
	failures += sizeof(nested_value) != sizeof(direct_nested_value);
	return failures;
}
