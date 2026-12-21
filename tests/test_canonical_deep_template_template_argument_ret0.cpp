// Template-template arguments nested through recursive template argument lists
// stay within the parser's depth bound and the normal process stack.

template <class T>
struct Wrap {
	T value;
};

template <template <class> class TT, class T>
struct Pair {
	TT<T> first;
};

using DeepPair = Pair<Wrap,
	Pair<Wrap,
		Pair<Wrap,
			Pair<Wrap,
				Pair<Wrap,
					Pair<Wrap,
						Pair<Wrap,
							Pair<Wrap,
								Pair<Wrap,
									Pair<Wrap,
										Pair<Wrap,
											Pair<Wrap,
												Pair<Wrap,
													Pair<Wrap,
														Pair<Wrap,
															Pair<Wrap, int>>>>>>>>>>>>>>>>;

int main() {
	return sizeof(DeepPair) > 0 ? 0 : 1;
}
