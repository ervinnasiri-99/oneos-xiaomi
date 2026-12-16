import android.content.Context;
import android.net.ConnectivityManager;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.Network;
import android.net.NetworkAgent;
import android.net.NetworkAgentConfig;
import android.net.NetworkCapabilities;
import android.net.NetworkProvider;
import android.net.RouteInfo;
import android.os.Looper;
import android.util.Log;

import java.lang.reflect.Constructor;
import java.lang.reflect.Method;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.NetworkInterface;
import java.util.Arrays;
import java.util.Collections;
import java.util.Enumeration;

/**
 * ErvinOS Guest Wi-Fi NetworkAgent (runs strictly inside isolated guest binderfs via app_process64).
 *
 * Registers an online, validated TRANSPORT_WIFI network with guest ConnectivityService so guest
 * apps (WebView, Chrome, Play Store, Settings) see real Wi-Fi connectivity over the already-working
 * host-bridged dnsproxyd/fwmarkd sockets. Zero mutations to host netd, wificond, or interfaces.
 */
public final class OneosNetAgent {
    private static final String TAG = "ErvinOS-NetAgent";

    private static final class ErvinWifiAgent extends NetworkAgent {
        ErvinWifiAgent(Context ctx, Looper looper, NetworkCapabilities nc,
                       LinkProperties lp, NetworkAgentConfig cfg, NetworkProvider provider) {
            super(ctx, looper, TAG, nc, lp, 60, cfg, provider);
        }

        @Override
        public void onNetworkUnwanted() {
            // Keep guest Wi-Fi agent alive across transient requests
        }
    }

    private static String detectActiveIface(Inet4Address[] outAddr) {
        try {
            Enumeration<NetworkInterface> ifaces = NetworkInterface.getNetworkInterfaces();
            while (ifaces != null && ifaces.hasMoreElements()) {
                NetworkInterface nif = ifaces.nextElement();
                if (!nif.isUp() || nif.isLoopback()) continue;
                String name = nif.getName();
                Enumeration<InetAddress> addrs = nif.getInetAddresses();
                while (addrs.hasMoreElements()) {
                    InetAddress a = addrs.nextElement();
                    if (a instanceof Inet4Address && !a.isLoopbackAddress()) {
                        outAddr[0] = (Inet4Address) a;
                        if (name.startsWith("wlan") || name.startsWith("eth")) {
                            return name;
                        }
                    }
                }
            }
        } catch (Throwable t) {
            System.err.println("[oneos-net] iface scan warn: " + t);
        }
        return "wlan0";
    }

    public static void main(String[] args) {
        try {
            Looper.prepareMainLooper();
            Class<?> atCls = Class.forName("android.app.ActivityThread");
            Object at = atCls.getMethod("systemMain").invoke(null);
            Context ctx = (Context) atCls.getMethod("getSystemContext").invoke(at);

            Inet4Address[] foundAddr = new Inet4Address[1];
            String iface = detectActiveIface(foundAddr);
            InetAddress localIp = foundAddr[0] != null
                    ? foundAddr[0]
                    : InetAddress.getByName("192.168.1.100");

            LinkProperties lp = new LinkProperties();
            lp.setInterfaceName(iface);

            Constructor<LinkAddress> laCtor = LinkAddress.class.getConstructor(InetAddress.class, int.class);
            lp.setLinkAddresses(Collections.singletonList(laCtor.newInstance(localIp, 24)));
            try {
                Class<?> ipPrefixCls = Class.forName("android.net.IpPrefix");
                Constructor<?> ipPrefixCtor = ipPrefixCls.getConstructor(InetAddress.class, int.class);
                Object zeroPrefix = ipPrefixCtor.newInstance(InetAddress.getByName("0.0.0.0"), 0);
                Constructor<RouteInfo> riCtor = RouteInfo.class.getConstructor(
                        ipPrefixCls, InetAddress.class, String.class);
                LinkProperties.class.getMethod("addRoute", RouteInfo.class)
                        .invoke(lp, riCtor.newInstance(zeroPrefix, null, iface));
            } catch (Throwable rt) {
                System.err.println("[oneos-net] route add warn: " + rt);
            }
            lp.setDnsServers(Arrays.asList(
                    InetAddress.getByName("8.8.8.8"),
                    InetAddress.getByName("1.1.1.1")));

            // Build NetworkCapabilities via reflection (handles @SystemApi Builder cleanly)
            Class<?> ncBuilderCls = Class.forName("android.net.NetworkCapabilities$Builder");
            Object ncBuilder = ncBuilderCls.getConstructor().newInstance();
            Method addTransport = ncBuilderCls.getMethod("addTransportType", int.class);
            Method addCap = ncBuilderCls.getMethod("addCapability", int.class);
            addTransport.invoke(ncBuilder, NetworkCapabilities.TRANSPORT_WIFI);
            int[] caps = new int[] {
                NetworkCapabilities.NET_CAPABILITY_INTERNET,
                NetworkCapabilities.NET_CAPABILITY_NOT_METERED,
                NetworkCapabilities.NET_CAPABILITY_TRUSTED,
                NetworkCapabilities.NET_CAPABILITY_NOT_RESTRICTED,
                NetworkCapabilities.NET_CAPABILITY_NOT_VPN,
                NetworkCapabilities.NET_CAPABILITY_FOREGROUND,
                NetworkCapabilities.NET_CAPABILITY_NOT_SUSPENDED,
                NetworkCapabilities.NET_CAPABILITY_VALIDATED,
                NetworkCapabilities.NET_CAPABILITY_NOT_ROAMING,
                NetworkCapabilities.NET_CAPABILITY_NOT_CONGESTED,
                28, // NET_CAPABILITY_NOT_VCN_MANAGED
                37, // NET_CAPABILITY_NOT_BANDWIDTH_CONSTRAINED
            };
            for (int c : caps) {
                try {
                    addCap.invoke(ncBuilder, c);
                } catch (Throwable ignored) {}
            }
            try {
                ncBuilderCls.getMethod("setLinkUpstreamBandwidthKbps", int.class).invoke(ncBuilder, 100000);
                ncBuilderCls.getMethod("setLinkDownstreamBandwidthKbps", int.class).invoke(ncBuilder, 100000);
            } catch (Throwable ignored) {}
            NetworkCapabilities nc = (NetworkCapabilities) ncBuilderCls.getMethod("build").invoke(ncBuilder);

            NetworkAgentConfig cfg = new NetworkAgentConfig.Builder()
                    .setLegacyType(ConnectivityManager.TYPE_WIFI)
                    .setLegacyTypeName("WIFI")
                    .build();

            NetworkProvider provider = new NetworkProvider(ctx, Looper.getMainLooper(), "ErvinOS-WiFi");
            ConnectivityManager cm = (ConnectivityManager) ctx.getSystemService(Context.CONNECTIVITY_SERVICE);
            try {
                ConnectivityManager.class.getMethod("registerNetworkProvider", NetworkProvider.class)
                        .invoke(cm, provider);
            } catch (Throwable t) {
                System.err.println("[oneos-net] registerNetworkProvider warn: " + t);
            }

            ErvinWifiAgent agent = new ErvinWifiAgent(ctx, Looper.getMainLooper(), nc, lp, cfg, provider);
            Network net = agent.register();
            agent.markConnected();
            System.out.println("ONEOS_NET_AGENT_ONLINE=1 iface=" + iface + " net=" + net);
            System.out.flush();
            Log.i(TAG, "Registered guest Wi-Fi NetworkAgent iface=" + iface + " net=" + net);

            Looper.loop();
        } catch (Throwable t) {
            System.err.println("ONEOS_NET_AGENT_ERR=" + t);
            t.printStackTrace(System.err);
            System.exit(1);
        }
    }
}
