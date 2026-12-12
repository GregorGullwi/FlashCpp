namespace east {
int adjust(short n) {
	return n + 4;
}
}

namespace west {
int adjust(short n) {
	return n + 8;
}
}

template<int (*F)(short)>
struct Callback {
	int run(short n) const {
		return F(n);
	}
};

int main() {
	Callback<&east::adjust> first;
	Callback<&west::adjust> second;
	return first.run(15) + second.run(15);
}
