#include <algorithm>
#include <chrono>
#include <memory>

#include <rclcpp/rclcpp.hpp>
#include <sensor_msgs/msg/image.hpp>

class TestImage final : public rclcpp::Node
{
public:
  TestImage() : Node("gravis_test_image")
  {
    const int width = declare_parameter<int>("width", 640);
    const int height = declare_parameter<int>("height", 480);
    const int fps = declare_parameter<int>("fps", 24);
    if (width < 1 || width > 1920 || height < 1 || height > 1080 || fps < 1 || fps > 60) {
      throw std::invalid_argument("Invalid test image dimensions or frame rate");
    }
    image_.width = width;
    image_.height = height;
    image_.encoding = "rgb8";
    image_.step = width * 3;
    image_.header.frame_id = "test_camera";
    image_.data.resize(image_.step * image_.height);
    publisher_ = create_publisher<sensor_msgs::msg::Image>("/camera/image_raw", rclcpp::SensorDataQoS());
    timer_ = create_wall_timer(std::chrono::microseconds(1'000'000 / fps), [this] { publish(); });
  }

private:
  void publish()
  {
    constexpr uint8_t palette[8][3]{
      {222, 226, 232}, {222, 191, 77}, {96, 192, 211}, {108, 190, 130},
      {181, 123, 194}, {201, 109, 91}, {92, 127, 193}, {36, 47, 56}};
    const auto mark = (frame_++ * 8) % image_.width;
    for (uint32_t y = 0; y < image_.height; ++y) {
      for (uint32_t x = 0; x < image_.width; ++x) {
        auto pixel = image_.data.begin() + y * image_.step + x * 3;
        if (y > image_.height * 3 / 4) {
          std::fill_n(pixel, 3, x >= mark && x < mark + 16 ? 225 : 28);
        } else {
          std::copy_n(palette[x * 8 / image_.width], 3, pixel);
        }
      }
    }
    image_.header.stamp = now();
    publisher_->publish(image_);
  }

  uint32_t frame_ = 0;
  sensor_msgs::msg::Image image_;
  rclcpp::Publisher<sensor_msgs::msg::Image>::SharedPtr publisher_;
  rclcpp::TimerBase::SharedPtr timer_;
};

int main(int argc, char ** argv)
{
  rclcpp::init(argc, argv);
  rclcpp::spin(std::make_shared<TestImage>());
  rclcpp::shutdown();
}
