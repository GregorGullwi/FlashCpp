// Qualified member calls inside a template keep [class.qual] lookup in the
// nominated base while overload resolution reads the substituted receiver's
// published semantic type. Mixed native widths select different base overloads.
struct PublishedBase {
	int pick(int value) const {
		return 10 + value;
	}

	int pick(long value) const {
		return 20 + static_cast<int>(value);
	}
};

template <class T>
struct PublishedHolder : PublishedBase {
	int tag() const {
		return static_cast<int>(sizeof(T));
	}

	int run(T value) const {
		return this->PublishedBase::pick(value) + tag() - static_cast<int>(sizeof(T));
	}
};

int main() {
	const int narrow = PublishedHolder<int>{}.run(2);
	const int wide = PublishedHolder<long>{}.run(3L);

	return narrow == 12 && wide == 23 ? 0 : 1;
}
