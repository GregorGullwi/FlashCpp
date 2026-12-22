int first_nested_class_data_value();
int second_nested_class_data_value();

int main() {
	return first_nested_class_data_value() == 50 && second_nested_class_data_value() == 450 ? 0 : 1;
}
