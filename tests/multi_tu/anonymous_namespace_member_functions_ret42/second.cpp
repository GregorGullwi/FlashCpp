namespace {
struct Widget {
	long long value;
	Widget();
	~Widget();
	long long get() const;
};
Widget::Widget() : value(22) {}
Widget::~Widget() {}
long long Widget::get() const { return value; }
}

int secondUnitWidgetValue() {
	Widget widget;
	return static_cast<int>(widget.get());
}
