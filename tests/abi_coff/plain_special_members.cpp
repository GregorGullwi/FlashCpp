namespace abi_plain {
struct Small {
	int value;
	Small();
	Small(const Small& other);
	Small& operator=(const Small& other);
};
Small::Small() : value(0) {}
Small::Small(const Small& other) : value(other.value) {}
Small& Small::operator=(const Small& other) {
	value = other.value;
	return *this;
}
long long use() {
	Small a;
	Small b(a);
	Small c;
	c = b;
	return static_cast<long long>(a.value);
}
}
