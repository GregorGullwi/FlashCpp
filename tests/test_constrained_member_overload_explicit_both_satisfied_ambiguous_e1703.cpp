template <class T>
concept NonEmpty = sizeof(T) > 0;

template <class T>
concept SmallerThanAScreen = sizeof(T) < 100;

template <class Owner>
struct Holder {
	template <class T>
	int pick(T) requires NonEmpty<T> { return 1; }

	template <class T>
	int pick(T) requires SmallerThanAScreen<T> { return 2; }
};

int main() {
	Holder<double> holder;
	return holder.pick<int>(7);
}
