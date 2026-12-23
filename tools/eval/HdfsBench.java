// one timed operation on HDFS, the counterpart of the worker of tools/eval/lan.py: started on the
// machine of a client by tools/eval/hdfs.py, it connects, waits for the instant given so that
// several start together, does the operation and prints one JSON object with its start, its end,
// its length `s` and the processor seconds it took, the Java machine's own start left out
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.lang.management.ManagementFactory;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Random;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import org.apache.hadoop.conf.Configuration;
import org.apache.hadoop.fs.FSDataInputStream;
import org.apache.hadoop.fs.FileStatus;
import org.apache.hadoop.fs.FileSystem;
import org.apache.hadoop.fs.Path;

public class HdfsBench{
	static double now(){ return System.currentTimeMillis() / 1e3; }

	static double cpu(){
		return ((com.sun.management.OperatingSystemMXBean) ManagementFactory.getOperatingSystemMXBean())
			.getProcessCpuTime() / 1e9;
	}

	static String sha(java.nio.file.Path file) throws Exception{
		MessageDigest digest = MessageDigest.getInstance("SHA-256");
		try (InputStream in = Files.newInputStream(file)){
			byte[] buffer = new byte[8 << 20];
			for (int n = in.read(buffer); n > 0; n = in.read(buffer)){
				digest.update(buffer, 0, n);
			}
		}
		StringBuilder hex = new StringBuilder();
		for (byte b : digest.digest()){
			hex.append(String.format("%02x", b));
		}
		return hex.toString();
	}

	static byte[] whole(FileSystem fs, Path path) throws Exception{
		byte[] out = new byte[(int) fs.getFileStatus(path).getLen()];
		try (FSDataInputStream in = fs.open(path)){
			in.readFully(0, out);
		}
		return out;
	}

	// random ranges of a file through one open stream, each compared with its source's bytes
	static String ranges(FileSystem fs, String[] a) throws Exception{
		int count = Integer.parseInt(a[4]);
		int length = Integer.parseInt(a[5]);
		Random random = new Random(Long.parseLong(a[6]));
		List<String> times = new ArrayList<>();
		int wrong = 0;
		byte[] got = new byte[length];
		byte[] want = new byte[length];
		try (FSDataInputStream in = fs.open(new Path(a[2])); RandomAccessFile source = new RandomAccessFile(a[3], "r")){
			for (int i = 0; i < count; ++i){
				long offset = (long) (random.nextDouble() * (source.length() - length));
				long t0 = System.nanoTime();
				in.readFully(offset, got);
				times.add(String.valueOf((System.nanoTime() - t0) / 1e9));
				source.seek(offset);
				source.readFully(want);
				wrong += Arrays.equals(got, want) ? 0 : 1;
			}
		}
		return "\"times\": [" + String.join(", ", times) + "], \"wrong\": " + wrong;
	}

	// every file of a local folder put under a prefix, on several threads as guildfs sync does
	static String smallPut(FileSystem fs, String[] a) throws Exception{
		ExecutorService pool = Executors.newFixedThreadPool(Integer.parseInt(a[4]));
		List<Future<?>> puts = new ArrayList<>();
		try (java.util.stream.Stream<java.nio.file.Path> files = Files.list(Paths.get(a[2]))){
			for (java.nio.file.Path file : (Iterable<java.nio.file.Path>) files::iterator){
				puts.add(pool.submit(() -> {
					fs.copyFromLocalFile(false, true, new Path(file.toString()), new Path(a[3] + file.getFileName()));
					return null;
				}));
			}
		}
		for (Future<?> put : puts){
			put.get();
		}
		pool.shutdown();
		return "\"files\": " + puts.size();
	}

	// every `step`-th file under a prefix read whole and compared with the local one of its name
	static String smallGet(FileSystem fs, String[] a) throws Exception{
		FileStatus[] listed = fs.listStatus(new Path(a[2]));
		Arrays.sort(listed);
		List<String> times = new ArrayList<>();
		int wrong = 0;
		for (int i = 0; i < listed.length; i += Integer.parseInt(a[4])){
			long t0 = System.nanoTime();
			byte[] got = whole(fs, listed[i].getPath());
			times.add(String.valueOf((System.nanoTime() - t0) / 1e9));
			wrong += Arrays.equals(got, Files.readAllBytes(Paths.get(a[3], listed[i].getPath().getName()))) ? 0 : 1;
		}
		return "\"times\": [" + String.join(", ", times) + "], \"wrong\": " + wrong;
	}

	public static void main(String[] a) throws Exception{
		FileSystem fs = FileSystem.get(new Configuration());
		fs.exists(new Path("/"));  // connected before the clock starts
		long wait = (long) ((Double.parseDouble(a[1]) - now()) * 1e3);
		if (wait > 0){
			Thread.sleep(wait);
		}
		double start = now();
		double used = cpu();
		long t0 = System.nanoTime();
		String more = "";
		double s = -1;
		double spent = -1;  // set with `s` where a check follows the operation
		switch (a[0]){
			case "put":
				fs.copyFromLocalFile(false, true, new Path(a[2]), new Path(a[3]));
				s = (System.nanoTime() - t0) / 1e9;
				spent = cpu() - used;
				Files.delete(Paths.get(a[2]));
				break;
			case "get":
				fs.copyToLocalFile(false, new Path(a[2]), new Path(a[3]), true);
				s = (System.nanoTime() - t0) / 1e9;
				spent = cpu() - used;
				more = "\"sha\": \"" + sha(Paths.get(a[3])) + "\"";
				Files.delete(Paths.get(a[3]));
				break;
			case "ranges":
				more = ranges(fs, a);
				break;
			case "small_put":
				more = smallPut(fs, a);
				break;
			case "ls":
				more = "\"entries\": " + fs.listStatus(new Path(a[2])).length;
				break;
			case "small_get":
				more = smallGet(fs, a);
				break;
			default:
				throw new IllegalArgumentException(a[0]);
		}
		s = s < 0 ? (System.nanoTime() - t0) / 1e9 : s;
		System.out.println("{\"start\": " + start + ", \"end\": " + (start + s) + ", \"s\": " + s + ", \"cpu_s\": "
			+ (spent < 0 ? cpu() - used : spent) + (more.isEmpty() ? "" : ", " + more) + "}");
		System.exit(0);
	}
}
