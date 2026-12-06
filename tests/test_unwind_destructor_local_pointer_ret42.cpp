int destruction_count = 0;
int observed_value = 0;

struct Guard {
	long long* target;
	short increment;

	Guard(long long& local, short amount) : target(&local), increment(amount) {}

	~Guard() {
		*target += increment;
		observed_value = static_cast<int>(*target);
		++destruction_count;
	}
};

void throwWithGuard() {
	long long local = 35;
	Guard guard(local, 7);
	throw 19;
}

int main() {
	try {
		throwWithGuard();
		return 1;
	} catch (int value) {
		if (value != 19 || destruction_count != 1) {
			return 2;
		}
	}
	return observed_value;
}
