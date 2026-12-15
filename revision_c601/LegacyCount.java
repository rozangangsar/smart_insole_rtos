import java.nio.file.*;
import java.util.*;
import com.example.smart_insole_gait_app.*;

class LegacyCount {
    public static void main(String[] args) throws Exception {
        System.out.println("session,foot,intervals,strict,flatFirst,heel,unrealistic");
        for (int i = 1; i <=14; i++) {
            List<String> rows=Files.readAllLines(Path.of(args[0],String.format("%02d.txt",i)));
            for (int side=0;side<2;side++) {
                InsoleSide foot=side==0?InsoleSide.LEFT:InsoleSide.RIGHT;
                AdaptivePressureGait proc=new AdaptivePressureGait(foot);
                int n=0,s=0,flat=0,h=0,rejected=0;
                ContactState prev=ContactState.AIR;
                for (String row:rows) {
                    String[] a=row.split(" ");
                    long t=Long.parseLong(a[0]);
                    List<Double> v=(a[1].equals("-")||a[2].equals("-")) ? null : Arrays.stream(a[1+side].split(",")).map(val->(double)Float.parseFloat(val)).toList();
                    var res=proc.process(t,v,List.of());
                    if (prev==ContactState.AIR && res.getState()==ContactState.FOOT_FLAT) flat++;
                    prev=res.getState();
                    if(res.getEvent()==GaitEvent.HES)h++;
                    var cycle=res.getCompletedCycle();
                    if(cycle!=null){
                        n++;
                        if(cycle.getEvents().equals(List.of(GaitEvent.HES,GaitEvent.FOF,GaitEvent.HER,GaitEvent.TOF,GaitEvent.HES)))s++;
                        var span=cycle.getEndTimestampNs()-cycle.getStartTimestampNs();
                        if(span<400000000L||span>4000000000L)rejected++;
                    }
                }
                System.out.println(i+","+foot+","+n+","+s+","+flat+","+h+","+rejected);
            }
        }
    }
}
