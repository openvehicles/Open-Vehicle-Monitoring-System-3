#include "mock_ovms.hpp"

MetricStore         g_metrics;
uint32_t            g_tick_count = 0;
std::function<void()> g_swap_hook;
std::function<void(const std::string&)> g_metric_hook;
int                 g_log_warnings = 0;
std::function<void(TickType_t)> g_delay_hook;
StandardMetricsType StandardMetrics;
OvmsMetrics         MyMetrics;
OvmsConfig          MyConfig;
OvmsCommandApp      MyCommandApp;
OvmsVehicleFactory  MyVehicleFactory;
OvmsNotify          MyNotify;
OvmsEvents          MyEvents;
pcpapp              MyPcpApp;
OvmsPollers         MyPollers;
