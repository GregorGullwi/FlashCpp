// Repeated speculative constant-expression probes while deducing conversion
// function template bounds must not publish records, handle slots, dependent
// facts, or instantiated roots that survive a rejected probe. Mixed native
// widths and two declaration orders exercise the same cleanup path with
// different parse orders; the committed results must remain usable afterwards.
// This is behavioral coverage; the journal-count regression is in FrontendContextTests.

template<class T, int N>
using ArrayRef = T (&)[N];

template<class T, int Bound>
struct ArraySource {
	T data[Bound];
	template<int N>
	operator ArrayRef<T, N>() const { return data; }
};

template<class T, int N>
int write_through(T (&values)[N], T value) {
	values[N - 1] = value;
	return static_cast<int>(sizeof(values) / sizeof(values[0]));
}

int main() {
	ArraySource<int, 3> small;
	int (&small_ref)[3] = small;
	ArraySource<long long, 5> wide;
	long long (&wide_ref)[5] = wide;
	ArraySource<short, 2> narrow;
	short (&narrow_ref)[2] = narrow;
	const int narrow_result = write_through(narrow_ref, 7);
	const int wide_result = write_through(wide_ref, 23);
	const int small_result = write_through(small_ref, 19);
	return narrow_result == 2 && wide_result == 5 && small_result == 3 && narrow.data[1] == 7 &&
		wide.data[4] == 23 && small.data[2] == 19 ? 42 : 1;
}
