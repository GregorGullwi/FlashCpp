template <class T>
concept Small = sizeof(T) <= 4;

template <class Owner>
struct Holder {
	template <class T>
	int choose(T) { return 2; }

	template <class T>
	int choose(T) requires Small<T> { return 1; }
};

struct Wide { char data[8]; };

int main() {
	Holder<int> holder;
	short narrow = 3;
	Wide custom;
	return holder.choose(narrow) == 1 && holder.choose(custom) == 2 ? 0 : 1;
}
