template <class T>
concept Small = sizeof(T) <= 4;

template <class T>
concept Large = sizeof(T) > 4;

template <class Owner>
struct Holder {
	template <class T>
	int pick(T) requires Small<T> { return 1; }

	template <class T>
	int pick(T) requires Large<T> { return 2; }
};

struct Wide { char data[8]; };

int main() {
	Holder<char> holder;
	long long wide = 7;
	short narrow = 3;
	Wide custom;
	return holder.pick(wide) == 2 && holder.pick(narrow) == 1 && holder.pick(custom) == 2 ? 0 : 1;
}
