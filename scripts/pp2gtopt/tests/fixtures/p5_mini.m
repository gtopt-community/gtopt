function mpc = p5_mini
%P5_MINI  Hand-made 4-bus MATPOWER case (gtopt, AGPL-3.0) for the P5 converter regressions (#963-#966).
%   Bus 1-2 at 230 kV, bus 3-4 at 115 kV.  Branch 2-3 (TAP 1, different
%   base kV) becomes a pandapower ``impedance`` element; branch 1-4 a
%   ``trafo`` (TAP 0.98); branch 3-4 is unrated (RATE_A 0).
mpc.version = '2';
mpc.baseMVA = 100;
%	bus_i	type	Pd	Qd	Gs	Bs	area	Vm	Va	baseKV	zone	Vmax	Vmin
mpc.bus = [
	1	3	0	0	0	0	1	1.0	0	230	1	1.1	0.9;
	2	2	90	30	0	5	1	1.0	0	230	1	1.1	0.9;
	3	1	100	35	0	0	1	1.0	0	115	1	1.1	0.9;
	4	2	80	20	0	-10	1	1.0	0	115	1	1.05	0.95;
];
%	bus	Pg	Qg	Qmax	Qmin	Vg	mBase	status	Pmax	Pmin
mpc.gen = [
	1	150	0	300	-300	1.02	100	1	250	10;
	2	50	0	100	-50	1.01	100	1	150	0;
	4	-20	0	60	-60	1.0	100	1	50	-40;
];
%	fbus	tbus	r	x	b	rateA	rateB	rateC	ratio	angle	status	angmin	angmax
mpc.branch = [
	1	2	0.01	0.085	0.176	250	250	250	0	0	1	-30	30;
	2	3	0.0	0.10	0.0	142	142	142	1.0	0	1	-30	30;
	1	4	0.0	0.0576	0.0	120	120	120	0.98	0	1	-30	30;
	3	4	0.017	0.092	0.158	0	0	0	0	0	1	-360	360;
];
%	1	startup	shutdown	n	c(n-1)	...	c0
mpc.gencost = [
	2	0	0	3	0.11	5	150;
	2	0	0	3	0.085	1.2	600;
	2	0	0	3	0.1225	1	335;
];
