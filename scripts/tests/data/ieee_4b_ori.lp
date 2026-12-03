\ File written by HiGHS .lp file handler
min
 obj: -1 demand_load_1_1_1_1 -1 demand_load_2_1_1_1 +0.02 generator_generation_1_1_1_1 +0.035000000000000003 generator_generation_2_1_1_1  +250
st
 bus_balance_1_1_1_1: +1 generator_generation_1_1_1_1 -1 line_flowp_1_1_1_1 -1 line_flowp_2_1_1_1 = +0
 bus_balance_2_1_1_1: +1 generator_generation_2_1_1_1 +1 line_flowp_1_1_1_1 -1 line_flowp_3_1_1_1 -1 line_flowp_4_1_1_1 = +0
 bus_balance_3_1_1_1: -1 demand_load_1_1_1_1 +1 line_flowp_2_1_1_1 +1 line_flowp_3_1_1_1 -1 line_flowp_5_1_1_1 = +0
 bus_balance_4_1_1_1: -1 demand_load_2_1_1_1 +1 line_flowp_4_1_1_1 +1 line_flowp_5_1_1_1 = +0
 line_theta_1_1_1_1: +0.081632653061224497 line_flowp_1_1_1_1 -0.9995835068721366 bus_theta_1_1_1_1 +0.9995835068721366 bus_theta_2_1_1_1 = -0
 line_theta_2_1_1_1: -0.9995835068721366 bus_theta_1_1_1_1 +0.081632653061224497 line_flowp_2_1_1_1 +0.9995835068721366 bus_theta_3_1_1_1 = -0
 line_theta_3_1_1_1: -0.9995835068721366 bus_theta_2_1_1_1 +0.9995835068721366 bus_theta_3_1_1_1 +0.12244897959183673 line_flowp_3_1_1_1 = -0
 line_theta_4_1_1_1: -0.9995835068721366 bus_theta_2_1_1_1 +0.081632653061224497 line_flowp_4_1_1_1 +0.9995835068721366 bus_theta_4_1_1_1 = -0
 line_theta_5_1_1_1: -0.9995835068721366 bus_theta_3_1_1_1 +0.9995835068721366 bus_theta_4_1_1_1 +0.12244897959183673 line_flowp_5_1_1_1 = -0
bounds
 demand_load_1_1_1_1 <= 150
 demand_load_2_1_1_1 <= 100
 generator_generation_1_1_1_1 <= 300
 generator_generation_2_1_1_1 <= 200
 -300 <= line_flowp_1_1_1_1 <= 300
 bus_theta_1_1_1_1 = 0
 -108.20833333333334 <= bus_theta_2_1_1_1 <= 108.20833333333334
 -300 <= line_flowp_2_1_1_1 <= 300
 -108.20833333333334 <= bus_theta_3_1_1_1 <= 108.20833333333334
 -200 <= line_flowp_3_1_1_1 <= 200
 -200 <= line_flowp_4_1_1_1 <= 200
 -108.20833333333334 <= bus_theta_4_1_1_1 <= 108.20833333333334
 -150 <= line_flowp_5_1_1_1 <= 150
end
