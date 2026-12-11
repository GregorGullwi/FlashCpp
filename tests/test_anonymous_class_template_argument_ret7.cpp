namespace {
struct Widget {
	int value;
};
}

template<class T> int readWidget(T value) {
	return value.value;
}

int main() {
	return readWidget(Widget{7});
}
